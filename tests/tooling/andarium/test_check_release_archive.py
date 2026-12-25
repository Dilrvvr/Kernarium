#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Andarium/scripts/check-release-archive.py holds a Release or AltStore archive to what any archive needs.

Each case builds a fixture application bundle, changes one thing and runs the
script on it. The Release and AltStore archives' build phase runs the script;
Debug builds, the Preview and an ordinary Release build do not, so a fixture with the example
handle stays usable everywhere else. The rows for the executable and the
frameworks link small libraries with the iPhone SDK's compiler: what the build
host leaves in them (a linker debug map, a home, volume or temporary path), a
guest section that carries such paths on purpose, the test bundles and
frameworks that run tests, a linked test-support library, and the name of a
setting that only the Simulator's runtimes read, and Bluetooth, which no archive
carries (no usage text, no background mode, no required capability and no load
command for the system's CoreBluetooth in any slice of the application's
executable, a dylib beside it or an embedded framework), and Face ID in
Android (the usage text the project states, and the load command for the
system's LocalAuthentication in the application's code). The libraries link
CoreBluetooth only where a case says so and LocalAuthentication unless it does,
and a bundle with no compiled executable has a minimal one that loads only
libSystem and LocalAuthentication. A malformed executable is a
valid one with a single field changed, so that it fails for that reason
alone.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import importlib.util  # noqa: E402
import io  # noqa: E402
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import traceback  # noqa: E402
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "support"))
import application_executable as minimal  # noqa: E402

REPOSITORY = Path(__file__).resolve().parents[3]
SCRIPT = REPOSITORY / "Andarium" / "scripts" / "check-release-archive.py"
HANDLE_KEY = "AndariumFollowXHandle"
FEEDBACK_KEY = "AndariumFeedbackAddress"
FACE_ID_KEY = minimal.FACE_ID_KEY
FACE_ID_TEXT = minimal.FACE_ID_TEXT
USAGE_KEY = "NSBluetoothAlwaysUsageDescription"
USAGE_TEXT = "Fixture text of the Bluetooth prompt."


def run_command(app: Path, *options: str) -> subprocess.CompletedProcess[str]:
    """The script as the build phase starts it: a process of its own."""
    return subprocess.run(
        [sys.executable, "-B", str(SCRIPT), *options, str(app)],
        check=False,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=120,
    )


def script_module():
    spec = importlib.util.spec_from_file_location("check_release_archive", SCRIPT)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECK = script_module()


def run(app: Path, *options: str) -> subprocess.CompletedProcess[str]:
    """The script's main() with the command line of `run_command`, and what it reports.

    The result carries the exit status the interpreter would report and the
    script's two streams: a script that exits with a message reports status 1
    and prints it, and an uncaught exception reports status 1 and prints its
    traceback. The cases run the script more than a thousand times, a process
    each would spend most of its time starting Python; `CommandLine` runs it as
    a command.
    """
    streams = [io.TextIOWrapper(io.BytesIO(), encoding="utf-8") for _ in range(2)]
    saved = sys.argv, sys.stdout, sys.stderr
    sys.argv = [str(SCRIPT), *options, str(app)]
    sys.stdout, sys.stderr = streams
    status = 0
    try:
        try:
            status = CHECK.main()
        except SystemExit as stop:
            if isinstance(stop.code, int) or stop.code is None:
                status = stop.code or 0
            else:
                print(stop.code, file=sys.stderr)
                status = 1
        except Exception:  # noqa: BLE001 - the traceback is what a command would report
            traceback.print_exc()
            status = 1
        for stream in streams:
            stream.flush()
    finally:
        sys.argv, sys.stdout, sys.stderr = saved
    out, err = (stream.buffer.getvalue().decode("utf-8") for stream in streams)
    return subprocess.CompletedProcess([sys.executable, str(SCRIPT)], status, out, err)


class Fixtures(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.count = 0

    def app(self, **info: object) -> Path:
        """A bundle with an Info.plist of `info` and the minimal executable; a value of None leaves the key out."""
        return self.app_with(minimal.executable(), **info)

    def app_with(self, code: bytes, **info: object) -> Path:
        """A bundle whose executable, named Andarium in its Info.plist, is `code`."""
        self.count += 1
        app = self.root / f"fixture-{self.count}" / "Andarium.app"
        app.mkdir(parents=True)
        (app / "Andarium").write_bytes(code)
        keys = {
            "CFBundleIdentifier": "org.example.Fixture",
            "CFBundleExecutable": "Andarium",
            FACE_ID_KEY: FACE_ID_TEXT,
            **info,
        }
        (app / "Info.plist").write_bytes(
            plistlib.dumps({k: v for k, v in keys.items() if v is not None})
        )
        return app

    def passes(self, app: Path) -> None:
        done = run(app)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def refuses(self, app: Path, expect: str) -> subprocess.CompletedProcess[str]:
        done = run(app)
        self.assertNotEqual(done.returncode, 0, done.stdout)
        self.assertIn(expect, done.stderr)
        self.assertNotIn("App Store", done.stdout + done.stderr)
        self.assertNotIn("Traceback", done.stderr)
        return done

    def refuses_alone(self, app: Path, expect: str) -> None:
        """Refused for `expect` and for nothing else: one line."""
        done = self.refuses(app, expect)
        self.assertEqual(len(done.stderr.strip().splitlines()), 1, done.stderr)


class CommandLine(Fixtures):
    """The script as the build phase runs it, a command: its status and its two streams."""

    def test_a_bundle_that_passes_is_ready_to_archive_and_exits_zero(self) -> None:
        done = run_command(self.app())
        self.assertEqual((done.returncode, done.stderr), (0, ""), done.stdout)
        self.assertIn("ready to archive", done.stdout)

    def test_a_refusal_exits_nonzero_and_says_why_on_standard_error(self) -> None:
        done = run_command(self.app(**{HANDLE_KEY: "with space"}))
        self.assertNotEqual(done.returncode, 0)
        self.assertIn(HANDLE_KEY, done.stderr)
        self.assertNotIn("ready to archive", done.stdout)
        self.assertNotIn("Traceback", done.stderr)

    def test_the_command_and_the_in_process_run_agree(self) -> None:
        background = self.app(UIBackgroundModes=["audio"])
        for app, options, expected_nonzero in (
            (self.app(), (), False),
            (self.app(**{HANDLE_KEY: "with space"}), (), True),
            (self.root / "missing", (), True),
            (background, ("--configuration", "Release"), False),
            (background, ("--configuration", "AltStore"), True),
        ):
            with self.subTest(app=app.name, options=options):
                command, inside = run_command(app, *options), run(app, *options)
                self.assertEqual(command.returncode != 0, expected_nonzero, command.stderr)
                self.assertEqual(
                    (command.returncode, command.stdout, command.stderr),
                    (inside.returncode, inside.stdout, inside.stderr),
                )

    def test_a_configuration_the_script_does_not_know_is_a_usage_error(self) -> None:
        done = run_command(self.app(), "--configuration", "Nonsense")
        self.assertEqual(done.returncode, 2)
        self.assertIn("--configuration", done.stderr)


class FollowXHandle(Fixtures):
    """The profile link the row opens is the developer's own, or there is none."""

    def test_a_bundle_with_no_handle_has_no_link(self) -> None:
        self.passes(self.app())

    def test_an_empty_handle_has_no_link(self) -> None:
        self.passes(self.app(**{HANDLE_KEY: ""}))

    def test_a_well_formed_handle_passes(self) -> None:
        for handle in ("real_handle", "a", "A1_b2", "abcdefghijklmno", "_underscore_"):
            with self.subTest(handle=handle):
                self.passes(self.app(**{HANDLE_KEY: handle}))

    def test_a_malformed_handle_is_refused(self) -> None:
        for handle in (
            "abcdefghijklmnop",
            "with.dot",
            "with space",
            "-dash",
            "x/y",
            "@name",
            "héllo",
            " ",
            "a\nb",
        ):
            with self.subTest(handle=handle):
                self.refuses(self.app(**{HANDLE_KEY: handle}), HANDLE_KEY)

    def test_a_handle_that_is_not_a_string_is_refused(self) -> None:
        for value in (7, True, ["real_handle"]):
            with self.subTest(value=value):
                self.refuses(self.app(**{HANDLE_KEY: value}), HANDLE_KEY)

    def test_the_example_handle_is_refused_in_every_case(self) -> None:
        # What Developer.local.xcconfig.example names: copied unchanged, it would ship a link to it.
        for handle in ("example_handle", "EXAMPLE_HANDLE", "Example_Handle"):
            with self.subTest(handle=handle):
                self.refuses(self.app(**{HANDLE_KEY: handle}), "example")

    def test_a_bundle_without_an_info_plist_is_refused(self) -> None:
        app = self.root / "bare" / "Andarium.app"
        app.mkdir(parents=True)
        self.refuses(app, "Info.plist")


class FeedbackReceiver(Fixtures):
    """Send feedback goes to the maker's own receiver, or the build has none."""

    def test_a_bundle_with_no_receiver_has_no_send_feedback(self) -> None:
        self.passes(self.app())
        self.passes(self.app(**{FEEDBACK_KEY: ""}))

    def test_a_well_formed_receiver_passes(self) -> None:
        for address in (
            "maker@mail.fixture",
            "a.b+c@mail.example.fixture",
            "a_b%c-d@x-y.mail.fixture",
            "m@a.bc",
        ):
            with self.subTest(address=address):
                self.passes(self.app(**{FEEDBACK_KEY: address}))

    def test_an_address_the_mail_cannot_go_to_is_refused(self) -> None:
        for address in (
            "maker",
            "maker@",
            "@mail.fixture",
            "a@b",
            "a@b.",
            "a b@mail.fixture",
            "a@b@mail.fixture",
            ".a@mail.fixture",
            "a..b@mail.fixture",
            "a@-b.fixture",
            "a@b-.fixture",
            "a@b.t1",
            "<a@mail.fixture>",
            "a@mail.fixture;",
            "x" * 65 + "@mail.fixture",
        ):
            with self.subTest(address=address):
                self.refuses(self.app(**{FEEDBACK_KEY: address}), FEEDBACK_KEY)

    def test_a_receiver_that_is_not_a_string_is_refused(self) -> None:
        for value in (7, True, ["maker@mail.fixture"]):
            with self.subTest(value=value):
                self.refuses(self.app(**{FEEDBACK_KEY: value}), FEEDBACK_KEY)

    def test_the_example_receiver_is_refused_in_every_case(self) -> None:
        # What Feedback.local.xcconfig.example names: copied unchanged, it would send the mail to it.
        for address in (
            "feedback@example.com",
            "Feedback@EXAMPLE.COM",
            "a@mail.example.org",
            "a@example.net",
        ):
            with self.subTest(address=address):
                self.refuses(self.app(**{FEEDBACK_KEY: address}), "example")

    def test_a_receiver_at_a_reserved_top_level_domain_is_refused_in_every_case(self) -> None:
        # RFC 2606 and RFC 6761 reserve these: no mailbox is at one, so the receiver is a placeholder.
        for address in (
            "maker@mail.test",
            "maker@mail.invalid",
            "maker@mail.example",
            "maker@mail.localhost",
            "maker@MAIL.TEST",
            "maker@Mail.Invalid",
            "maker@mail.EXAMPLE",
            "maker@mail.LocalHost",
            "a.b+c@mail.example.invalid",
            "a_b%c-d@x-y.mail.test",
        ):
            with self.subTest(address=address):
                self.refuses(self.app(**{FEEDBACK_KEY: address}), "placeholder")


class UpdateAddress(Fixtures):
    """The update notice reads the maker's own address, or the build has none."""

    KEYS = {
        "UpdateSourceHost": "updates.maker.test",
        "UpdateSourcePath": "/apps/source.json",
        "UpdateLinkHosts": "*.cdn.maker.test files.maker.test",
        "UpdateAppIdentifier": "org.example.Fixture",
        "LSApplicationQueriesSchemes": ["altstore", "sidestore"],
    }

    def update(self, **changes: object) -> Path:
        return self.app(**{**self.KEYS, **changes})

    def test_a_bundle_with_no_address_has_no_notice(self) -> None:
        self.passes(self.app())
        self.passes(self.app(UpdateSourceHost=""))

    def test_an_altstore_bundle_has_no_update_key_and_no_url_scheme(self) -> None:
        # The AltStore configuration reads no source and declares no altstore, sidestore or stikdebug scheme: none of
        # the keys is in its Info.plist, and the scan holds it to nothing the notice would need.
        self.passes(self.app(LSApplicationQueriesSchemes=None, AndariumFollowXHandle="a_developer"))
        self.refuses(self.update(LSApplicationQueriesSchemes=None), "LSApplicationQueriesSchemes")

    def test_a_complete_address_passes(self) -> None:
        self.passes(self.update())
        self.passes(self.update(UpdateLinkHosts=""))
        self.passes(self.update(UpdateLinkHosts=None))
        self.passes(self.update(UpdateLinkHosts="Files.Maker.Test"))
        self.passes(self.update(LSApplicationQueriesSchemes=["sidestore", "altstore", "other"]))

    def test_a_host_the_notice_does_not_read_is_refused(self) -> None:
        for host in (
            "Maker.Test",
            "maker",
            "a b.test",
            "-a.test",
            "a-.test",
            "a..test",
            ".test",
            "maker.test.",
            "maker.test:8443",
            "https://maker.test",
            "maker.test/x",
            "user@maker.test",
            "mäker.test",
            "a" * 64 + ".test",
            "a." * 130 + "test",
            7,
        ):
            with self.subTest(host=host):
                self.refuses(self.update(UpdateSourceHost=host), "UpdateSourceHost")

    def test_the_example_address_is_refused(self) -> None:
        # What Update.local.xcconfig.example names: copied unchanged, it would ship a read of it.
        for host in (
            "example.com",
            "example.org",
            "example.net",
            "www.example.com",
            "a.b.example.org",
        ):
            with self.subTest(host=host):
                self.refuses(self.update(UpdateSourceHost=host), "example")

    def test_a_path_the_notice_does_not_read_is_refused(self) -> None:
        for path in ("source.json", "", "/a b", "/a?b=1", "/a#b", "/" + "a" * 512, 7, "/a\n"):
            with self.subTest(path=path):
                self.refuses(self.update(UpdateSourcePath=path), "UpdateSourcePath")
        self.refuses(self.update(UpdateSourcePath=None), "UpdateSourcePath")

    def test_a_link_host_that_is_no_host_or_is_the_example_is_refused(self) -> None:
        for hosts in (
            "*",
            "*.",
            "a_b.c",
            "*.example.com",
            "example.org",
            "files.maker.test *.example.net",
            "https://maker.test",
            "maker.test:443",
            7,
        ):
            with self.subTest(hosts=hosts):
                self.refuses(self.update(UpdateLinkHosts=hosts), "UpdateLinkHosts")

    def test_the_original_identifier_is_the_bundles_own(self) -> None:
        # The build copies PRODUCT_BUNDLE_IDENTIFIER into the key; a tool re-signs the bundle, not the key.
        for identifier in (None, "", "org.example.Other", "org example", 7):
            with self.subTest(identifier=identifier):
                self.refuses(self.update(UpdateAppIdentifier=identifier), "UpdateAppIdentifier")

    def test_the_sideloading_apps_must_be_askable(self) -> None:
        # Without the two query schemes the system never says a tool is installed, and the rows never show.
        for schemes in (None, [], ["altstore"], ["sidestore"], ["other"], "altstore sidestore"):
            with self.subTest(schemes=schemes):
                self.refuses(
                    self.update(LSApplicationQueriesSchemes=schemes), "LSApplicationQueriesSchemes"
                )

    def test_every_problem_is_named(self) -> None:
        done = run(
            self.update(UpdateSourceHost="example.com", UpdateAppIdentifier="org.example.Other")
        )
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("UpdateSourceHost", done.stderr)
        self.assertIn("UpdateAppIdentifier", done.stderr)


# Libraries of one thing each, linked for the iPhone SDK. A path in a string is
# what a dependency compiles in from the prefix it was built under.
CLEAN = "int fixture(int value) { return value + 1; }\n"
HOME_PATH = 'const char *fixture(void) { return "/Users/NAME/work/project/file.c"; }\n'
VOLUME_PATH = 'const char *fixture(void) { return "/Volumes/NAME/prefix/share/locale"; }\n'
VOLUME_NAME_WITH_SPACE = 'const char *fixture(void) { return "/Volumes/NAME 2/prefix/lib"; }\n'
TEMPORARY_PATH = (
    "const char *fixture(void) {"
    ' return "/private" "/var/folders/NAME/T/source-build.abc123/stage"; }\n'
)
# Strings that are no path of a build: the volumes directory alone, a format for
# one, a different directory of a temporary tree, and the neutral directory the
# dependency builds compile in.
HARMLESS_PATHS = (
    "const char *const fixture[] = {\n"
    '  "/Volumes/", "/Volumes/%s", "/Volumes/%s/lib", "/Users/%s/Library", "/var/folders/", "/tmp/mesa_%s",\n'
    # Patterns and templates, as a tool's own help or matching code carries them.
    '  "/Users/[^/\\\\s\\"\']+", "/Users/<name>/Library", "/Users/$USER/Library", "/Volumes/{volume}/data",\n'
    '  "/Users/${USER}/x", "/Volumes/[^/]+/x", "/Users/(\\\\w+)/x", "/Users/\\\\w+/x", "/Users/.*/x",\n'
    '  "/Users/<user>/x", "/Users/%1$s/x", "/Volumes/%@/x",\n'
    '  "/nonexistent/share/locale",\n'
    "};\n"
)
# A symbol of the test-support library, as Swift mangles a type of its module.
TEST_SUPPORT_SYMBOL = "int _s23AndariumCoreTestSupport17NetworkPathScriptVMn(void) { return 1; }\n"
GUEST_HOST_TEST_SUPPORT_SYMBOL = (
    "int _s24GuestHostCoreTestSupport13GamepadScriptV5namesSaySSGvgZ(void) { return 1; }\n"
)
# The name of the setting that asks a Simulator runtime for the silent audio output, as that runtime
# keeps it.
SIMULATOR_SETTING = 'const char *fixture(void) { return "KERNARIUM_AUDIO_OUTPUT"; }\n'
DEBUG_SETTING = 'const char *fixture(void) { return "ANDARIUM_SPEECH_CHECK"; }\n'
COLD_CACHE_SETTING = 'const char *fixture(void) { return "KERNARIUM_COLD_METAL_CACHE"; }\n'
SDK = ["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64-apple-ios27.0"]
LINK_BLUETOOTH = ["-framework", "CoreBluetooth"]
# The application's code loads this for Face ID: every library the cases link has it unless a case says not.
LINK_LOCAL_AUTHENTICATION = ["-framework", "LocalAuthentication"]
SDK_ARM64E = ["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios27.0"]


def tool(command: list[str], cwd: Path | None = None) -> None:
    done = subprocess.run(
        command,
        cwd=cwd,
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=120,
    )
    if done.returncode != 0:
        raise AssertionError(f"{' '.join(command[:4])} failed:\n{done.stdout}")


class Libraries(Fixtures):
    """Application bundles around compiled libraries: the executable, and a framework named Runtime."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.libraries = Path(tempfile.mkdtemp(prefix="andarium-archive-"))
        cls.addClassCleanup(shutil.rmtree, cls.libraries, True)

    @classmethod
    def build(
        cls, name: str, source: str, *extra: str, bluetooth: bool = False, face_id: bool = True
    ) -> Path:
        """A library of `source`; it links CoreBluetooth only if `bluetooth` is True, and LocalAuthentication,
        which the application's code loads for Face ID, unless `face_id` is False."""
        output = cls.libraries / f"lib{name}.dylib"
        if not output.exists():
            (cls.libraries / f"{name}.c").write_text(source, encoding="utf-8")
            tool(
                [
                    *SDK,
                    "-dynamiclib",
                    str(cls.libraries / f"{name}.c"),
                    "-o",
                    str(output),
                    f"-Wl,-install_name,@rpath/{output.name}",
                    *(LINK_LOCAL_AUTHENTICATION if face_id else []),
                    *extra,
                    *(LINK_BLUETOOTH if bluetooth else []),
                ]
            )
        return output

    @classmethod
    def stub(cls, name: str, install_name: str) -> Path:
        """A library of one function that installs itself as `install_name`."""
        return cls.build(
            f"stub-{name}",
            f"int stub_{name.replace('-', '_')}(void) {{ return 1; }}\n",
            f"-Wl,-install_name,{install_name}",
        )

    @classmethod
    def build_loading(cls, name: str, *stubs: Path, bluetooth: bool = False) -> Path:
        """A library that links the `stubs`, so that its load commands name their install names."""
        output = cls.libraries / f"lib{name}.dylib"
        if not output.exists():
            (cls.libraries / f"{name}.c").write_text(CLEAN, encoding="utf-8")
            tool(
                [
                    *SDK,
                    "-dynamiclib",
                    str(cls.libraries / f"{name}.c"),
                    *map(str, stubs),
                    "-o",
                    str(output),
                    f"-Wl,-install_name,@rpath/{output.name}",
                    *LINK_LOCAL_AUTHENTICATION,
                    *(LINK_BLUETOOTH if bluetooth else []),
                ]
            )
        return output

    @classmethod
    def build_with_debug_map(
        cls,
        name: str,
        directory: str | None = None,
        work_name: str = "Volumes/NAME",
        stubs: tuple[Path, ...] = (),
        source: str = CLEAN,
    ) -> Path:
        """A library linked from an object compiled with -g: the linker keeps a
        debug map whose N_OSO entry names the object file, which sits in
        `work_name` below the fixtures' directory (by default one that looks
        like a mounted volume). `directory` is the compilation directory the
        map's N_SO entries name. `stubs` are linked in."""
        output = cls.libraries / f"lib{name}.dylib"
        if not output.exists():
            work = cls.libraries / work_name
            work.mkdir(parents=True, exist_ok=True)
            (work / f"{name}.c").write_text(source, encoding="utf-8")
            tool(
                [
                    *SDK,
                    "-g",
                    *([f"-fdebug-compilation-dir={directory}"] if directory else []),
                    "-c",
                    f"{name}.c" if directory else str(work / f"{name}.c"),
                    "-o",
                    str(work / f"{name}.o"),
                ],
                cwd=work,
            )
            tool(
                [
                    *SDK,
                    "-dynamiclib",
                    str(work / f"{name}.o"),
                    *map(str, stubs),
                    "-o",
                    str(output),
                    f"-Wl,-install_name,@rpath/{output.name}",
                    *LINK_LOCAL_AUTHENTICATION,
                ]
            )
            assert f"/{work_name}/".encode() in output.read_bytes(), (
                "the debug map names no object under the directory"
            )
        return output

    @classmethod
    def strip_debug_map(cls, library: Path) -> Path:
        """The same library after `strip -S`, as the packaging leaves it."""
        stripped = library.with_name(f"{library.stem}-stripped.dylib")
        if not stripped.exists():
            shutil.copyfile(library, stripped)
            tool(["xcrun", "--sdk", "iphoneos", "strip", "-S", str(stripped)])
        return stripped

    def bundle(self, executable: Path, framework: Path | None = None) -> Path:
        """An application whose executable is `executable` and which embeds `framework` as Runtime."""
        self.count += 1
        app = self.root / f"bundle-{self.count}" / "Andarium.app"
        app.mkdir(parents=True)
        shutil.copyfile(executable, app / "Andarium")
        info = {
            "CFBundleIdentifier": "org.example.Fixture",
            "CFBundleExecutable": "Andarium",
            FACE_ID_KEY: FACE_ID_TEXT,
        }
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        if framework is not None:
            runtime = app / "Frameworks" / "Runtime.framework"
            runtime.mkdir(parents=True)
            shutil.copyfile(framework, runtime / "Runtime")
            (runtime / "Info.plist").write_bytes(
                plistlib.dumps(
                    {"CFBundleIdentifier": "org.example.Runtime", "CFBundleExecutable": "Runtime"}
                )
            )
        return app


class HostTraces(Libraries):
    """A build leaves nothing of the machine that built it in the host code."""

    def test_clean_code_passes_as_the_executable_and_as_a_framework(self) -> None:
        clean = self.build("clean", CLEAN)
        self.passes(self.bundle(clean, framework=clean))

    def test_a_guest_section_may_carry_the_build_hosts_paths(self) -> None:
        # The kernel image rides in a section of its own, built elsewhere.
        guest = self.libraries / "guest.bin"
        guest.write_bytes(b"\0UML_ROOTFS\0/Users/NAME/built/here.c\0/Volumes/NAME/built/here.c\0")
        carrier = self.build("carrier", CLEAN, "-Wl,-sectcreate,__TEXT,__uml_elf," + str(guest))
        self.assertIn(b"/Users/NAME/built", carrier.read_bytes())
        self.passes(self.bundle(self.build("clean", CLEAN), framework=carrier))

    def test_a_home_directory_path_is_refused(self) -> None:
        homed, clean = self.build("homed", HOME_PATH), self.build("clean", CLEAN)
        self.refuses(self.bundle(homed), "/Users/NAME/work/project/file.c")
        self.refuses(
            self.bundle(clean, framework=homed),
            "Runtime.framework/Runtime: names a path under a home directory",
        )

    def test_a_home_directory_path_that_is_not_utf8_is_refused_without_a_traceback(self) -> None:
        library = self.build(
            "home-not-utf8",
            'const char *fixture(void) { return "/Users/\\377\\376/work/file.c"; }\n',
        )
        self.assertIn(b"/Users/\xff\xfe/work/file.c", library.read_bytes())
        self.refuses(
            self.bundle(library),
            "Andarium: names a path under a home directory (1): /Users/\\xff\\xfe/work/file.c",
        )
        self.refuses(
            self.bundle(self.build("clean", CLEAN), framework=library),
            "Runtime.framework/Runtime: names a path under a home directory (1): /Users/\\xff\\xfe/work/file.c",
        )

    def test_a_volume_path_is_refused(self) -> None:
        volumed, spaced = (
            self.build("volumed", VOLUME_PATH),
            self.build("spaced", VOLUME_NAME_WITH_SPACE),
        )
        clean = self.build("clean", CLEAN)
        self.refuses(self.bundle(volumed), "/Volumes/NAME/prefix/share/locale")
        self.refuses(
            self.bundle(clean, framework=volumed),
            "Runtime.framework/Runtime: names a path on a mounted volume",
        )
        self.refuses(self.bundle(clean, framework=spaced), "/Volumes/NAME 2/prefix/lib")

    def test_a_volume_or_home_directory_of_any_name_is_refused(self) -> None:
        # Any character a path component can hold: spaces, parentheses, non-ASCII.
        clean = self.build("clean", CLEAN)
        for index, (kind, name) in enumerate(
            (
                ("volume", "Build (CI)"),
                ("volume", "ビルド"),
                ("volume", "Build Data"),
                ("volume", "Build [2] & Co."),
                ("home", "Jane Doe"),
                ("home", "名前"),
                ("home", "o'brien (work)"),
                # A literal name that merely begins with a bracket, a brace, a
                # parenthesis or @ is a path: a disk called "[CI] Build SSD" is a
                # realistic build location. Only a recognizable pattern or
                # placeholder (below) is no path.
                ("volume", "[CI] Build SSD"),
                ("volume", "(Backup) Disk"),
                ("volume", "{CI} Disk"),
                ("volume", "@Build Disk"),
                ("volume", "{CI}"),
                ("home", "(work) jane"),
                ("home", "{jane} home"),
                ("home", "@jane"),
                ("home", "[ci] runner"),
                ("home", "<jane> home"),
                ("home", "$jane"),
            )
        ):
            root = "Volumes" if kind == "volume" else "Users"
            named = self.build(
                f"named{index}",
                f'const char *fixture(void) {{ return "/{root}/{name}/prefix/lib"; }}\n',
            )
            label = "a mounted volume" if kind == "volume" else "a home directory"
            with self.subTest(kind=kind, name=name):
                self.refuses(
                    self.bundle(named),
                    f"names a path on {label}"
                    if kind == "volume"
                    else f"names a path under {label}",
                )
                self.refuses(
                    self.bundle(clean, framework=named), "Runtime.framework/Runtime: names a path"
                )

    def test_a_compiled_source_path_on_a_bracketed_volume_is_refused(self) -> None:
        # A framework's compiled __FILE__ string on a disk called "[CI] Build SSD".
        source = self.build(
            "bracketed",
            'const char *fixture(void) { return "/Volumes/[CI] Build SSD/checkout/source.c"; }\n',
        )
        clean = self.build("clean", CLEAN)
        self.refuses(
            self.bundle(clean, framework=source),
            "Runtime.framework/Runtime: names a path on a mounted volume (1): /Volumes/[CI] Build SSD/checkout/source.c",
        )

    def test_a_temporary_directory_path_is_refused(self) -> None:
        temporary, clean = self.build("temporary", TEMPORARY_PATH), self.build("clean", CLEAN)
        self.refuses(self.bundle(temporary), "names a path in a temporary build directory")
        self.refuses(
            self.bundle(clean, framework=temporary), "/var/folders/NAME/T/source-build.abc123/stage"
        )

    def test_strings_that_are_no_path_of_a_build_pass(self) -> None:
        harmless = self.build("harmless", HARMLESS_PATHS)
        self.passes(self.bundle(harmless, framework=harmless))

    def test_a_framework_with_a_debug_map_is_refused_and_the_executable_is_not(self) -> None:
        # Xcode strips the application's own executable when it archives, so
        # only an embedded framework's map is the check's concern.
        mapped, clean = self.build_with_debug_map("mapped"), self.build("clean", CLEAN)
        self.passes(self.bundle(mapped))
        self.refuses(
            self.bundle(clean, framework=mapped),
            "Runtime.framework/Runtime: carries the linker's debug map",
        )
        # The map is reported once, as the map: its object paths are no path of
        # the code.
        done = run(self.bundle(clean, framework=mapped))
        self.assertNotIn("mounted volume", done.stderr)

    def test_the_source_directory_of_a_debug_map_is_not_reported_as_a_path(self) -> None:
        mapped_home, clean = (
            self.build_with_debug_map("mapped-home", "/Users/NAME/src"),
            self.build("clean", CLEAN),
        )
        self.passes(self.bundle(mapped_home))
        app = self.bundle(clean, framework=mapped_home)
        self.refuses(app, "Runtime.framework/Runtime: carries the linker's debug map")
        self.assertNotIn("home directory", run(app).stderr)

    def test_a_framework_stripped_of_its_debug_map_passes(self) -> None:
        stripped = self.strip_debug_map(self.build_with_debug_map("mapped"))
        self.passes(self.bundle(stripped, framework=stripped))


class TestBundles(Libraries):
    """An application that tests hosted carries none of what ran them."""

    MEMBERS = (
        ("PlugIns/FixtureTests.xctest", True),
        ("Frameworks/XCTest.framework", True),
        ("Frameworks/XCUIAutomation.framework", True),
        ("Frameworks/Testing.framework", True),
        ("Frameworks/_Testing_Foundation.framework", True),
        ("Frameworks/AndariumCoreTestSupport.framework", True),
        ("Frameworks/AppIntentsTesting.framework", True),
        ("Frameworks/Evaluations.framework", True),
        ("Frameworks/StoreKitTest.framework", True),
        ("Frameworks/XCTestSupport.framework", True),
        ("Frameworks/libXCTestBundleInject.dylib", False),
        ("Frameworks/lib_TestingInterop.dylib", False),
        ("Frameworks/libXCTestSwiftSupport.dylib", False),
        ("Frameworks/libAndariumCoreTestSupport.dylib", False),
    )

    def test_a_test_bundle_or_test_framework_is_refused(self) -> None:
        clean = self.build("clean", CLEAN)
        for relative, is_directory in self.MEMBERS:
            with self.subTest(relative):
                app = self.bundle(clean, framework=clean)
                member = app / relative
                if is_directory:
                    member.mkdir(parents=True)
                    (member / "Info.plist").write_bytes(
                        plistlib.dumps({"CFBundleIdentifier": "org.example.Test"})
                    )
                else:
                    shutil.copyfile(clean, member)
                self.refuses(app, f"{relative}: a test bundle or test framework")

    def test_the_applications_own_frameworks_are_not_test_support(self) -> None:
        clean = self.build("clean", CLEAN)
        app = self.bundle(clean, framework=clean)
        (app / "Frameworks" / "Support.framework").mkdir()
        (app / "PlugIns").mkdir()
        self.passes(app)


class LoadedTestLibraries(Libraries):
    """No load command names a library that only tests load, whatever is embedded."""

    INSTALL_NAMES = (
        "@rpath/Testing.framework/Testing",
        "@rpath/_Testing_Foundation.framework/_Testing_Foundation",
        "@rpath/XCTest.framework/XCTest",
        "@rpath/AppIntentsTesting.framework/AppIntentsTesting",
        "@rpath/libXCTestSwiftSupport.dylib",
        "@rpath/lib_TestingInterop.dylib",
        "@rpath/AndariumCoreTestSupport.framework/AndariumCoreTestSupport",
        # The developer directory of a platform holds only developer libraries.
        "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/Library/Frameworks/Some.framework/Some",
        "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/usr/lib/libSome.dylib",
    )

    def test_a_load_command_for_a_test_library_is_refused_with_no_copy_embedded(self) -> None:
        clean = self.build("clean", CLEAN)
        for index, install_name in enumerate(self.INSTALL_NAMES):
            loading = self.build_loading(f"loading{index}", self.stub(f"test{index}", install_name))
            self.assertIn(install_name.encode(), loading.read_bytes())
            with self.subTest(install_name):
                self.refuses(self.bundle(loading), f"Andarium: loads {install_name}")
                self.refuses(
                    self.bundle(clean, framework=loading),
                    f"Runtime.framework/Runtime: loads {install_name}",
                )

    def test_the_load_commands_of_a_clean_library_pass(self) -> None:
        # The system's libraries and an embedded framework of the application's own.
        own = self.stub("own", "@rpath/Runtime.framework/Runtime")
        loading = self.build_loading("loading-clean", own)
        self.passes(self.bundle(loading, framework=self.build("clean", CLEAN)))


class LinkedTestSupport(Libraries):
    """No library that only tests link is linked into the application."""

    def test_a_linked_test_support_library_is_refused(self) -> None:
        clean = self.build("clean", CLEAN)
        for module, source in (
            ("AndariumCoreTestSupport", TEST_SUPPORT_SYMBOL),
            ("GuestHostCoreTestSupport", GUEST_HOST_TEST_SUPPORT_SYMBOL),
        ):
            with self.subTest(module=module):
                linked = self.build(f"linked-{module}", source)
                self.refuses(self.bundle(linked), f"Andarium: links {module}")
                self.refuses(
                    self.bundle(clean, framework=linked),
                    f"Runtime.framework/Runtime: links {module}",
                )

    def test_the_name_in_a_debug_map_only_is_not_linkage(self) -> None:
        # A Derived Data directory of that name puts it in the object paths and
        # the source directory of the executable's debug map, which Xcode
        # strips when it archives.
        mapped = self.build_with_debug_map(
            "mapped-support",
            "/derived/AndariumCoreTestSupport-build/src",
            "derived/AndariumCoreTestSupport-build",
        )
        self.assertIn(b"AndariumCoreTestSupport-build", mapped.read_bytes())
        self.passes(self.bundle(mapped))

    def test_a_real_load_command_still_fails_beside_the_debug_map(self) -> None:
        stub = self.stub(
            "support", "@rpath/AndariumCoreTestSupport.framework/AndariumCoreTestSupport"
        )
        mapped = self.build_with_debug_map(
            "mapped-loading", None, "derived/AndariumCoreTestSupport-build", stubs=(stub,)
        )
        self.refuses(
            self.bundle(mapped),
            "Andarium: loads @rpath/AndariumCoreTestSupport.framework/AndariumCoreTestSupport",
        )

    def test_a_symbol_of_the_library_still_fails_with_a_debug_map(self) -> None:
        # Symbol names that a function's debug stab shares with the symbol are evidence too.
        mapped = self.build_with_debug_map(
            "mapped-symbol", None, "derived/Other-build", source=TEST_SUPPORT_SYMBOL
        )
        self.refuses(self.bundle(mapped), "Andarium: links AndariumCoreTestSupport")


class SimulatorOnlySettings(Libraries):
    """An archive holds the device's runtimes, which read no setting of the Simulator's."""

    def test_the_name_of_the_silent_audio_output_is_refused_in_the_executable_and_in_a_framework(
        self,
    ) -> None:
        named, clean = (
            self.build("simulator-setting", SIMULATOR_SETTING),
            self.build("clean", CLEAN),
        )
        self.assertIn(b"KERNARIUM_AUDIO_OUTPUT", named.read_bytes())
        self.refuses(self.bundle(named), "Andarium: carries KERNARIUM_AUDIO_OUTPUT")
        self.refuses(
            self.bundle(clean, framework=named),
            "Runtime.framework/Runtime: carries KERNARIUM_AUDIO_OUTPUT",
        )

    def test_code_without_the_name_passes(self) -> None:
        clean = self.build("clean", CLEAN)
        self.passes(self.bundle(clean, framework=clean))

    def test_the_name_in_a_guest_section_is_not_the_hosts(self) -> None:
        # The guest's own sections carry what was built elsewhere.
        guest = self.libraries / "guest-setting.bin"
        guest.write_bytes(b"\0UML_ROOTFS\0KERNARIUM_AUDIO_OUTPUT\0")
        carrier = self.build(
            "carrier-setting", CLEAN, "-Wl,-sectcreate,__TEXT,__uml_elf," + str(guest)
        )
        self.assertIn(b"KERNARIUM_AUDIO_OUTPUT", carrier.read_bytes())
        self.passes(self.bundle(self.build("clean", CLEAN), framework=carrier))


class DebugOnlySettings(Libraries):
    """A Release build compiles out the launch settings of Debug and measurement builds."""

    def test_the_name_of_the_speech_check_switch_is_refused_in_the_executable_and_in_a_framework(
        self,
    ) -> None:
        named, clean = self.build("debug-setting", DEBUG_SETTING), self.build("clean", CLEAN)
        self.assertIn(b"ANDARIUM_SPEECH_CHECK", named.read_bytes())
        self.refuses(self.bundle(named), "Andarium: carries ANDARIUM_SPEECH_CHECK")
        self.refuses(
            self.bundle(clean, framework=named),
            "Runtime.framework/Runtime: carries ANDARIUM_SPEECH_CHECK",
        )

    def test_a_build_that_reads_the_cold_metal_cache_switch_is_refused(self) -> None:
        named = self.build("cold-cache-setting", COLD_CACHE_SETTING)
        self.assertIn(b"KERNARIUM_COLD_METAL_CACHE", named.read_bytes())
        self.refuses(self.bundle(named), "Andarium: carries KERNARIUM_COLD_METAL_CACHE")


class BluetoothArchive(Libraries):
    """An archive carries nothing of Bluetooth: no usage text, no background mode, no required capability that names
    it and no load command for CoreBluetooth in any code of the application."""

    CORE_BLUETOOTH = "/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth"
    HAS_BLUETOOTH = "loads CoreBluetooth.framework"

    @classmethod
    def build_weakly_loading(cls, name: str, stub: Path) -> Path:
        """A library that links `stub` weakly, as a framework of an optional feature does."""
        output = cls.libraries / f"lib{name}.dylib"
        if not output.exists():
            (cls.libraries / f"{name}.c").write_text(CLEAN, encoding="utf-8")
            tool(
                [
                    *SDK,
                    "-dynamiclib",
                    str(cls.libraries / f"{name}.c"),
                    f"-Wl,-weak_library,{stub}",
                    "-o",
                    str(output),
                    f"-Wl,-install_name,@rpath/{output.name}",
                    *LINK_LOCAL_AUTHENTICATION,
                ]
            )
        return output

    @classmethod
    def with_core_bluetooth(cls) -> Path:
        return cls.build("with-core-bluetooth", CLEAN, bluetooth=True)

    def test_an_application_without_the_text_or_the_framework_passes(self) -> None:
        clean = self.build("clean", CLEAN)
        self.assertNotIn(b"CoreBluetooth", clean.read_bytes())
        self.passes(self.bundle(clean))
        self.passes(self.bundle(clean, framework=clean))

    def test_a_usage_text_is_refused_by_name(self) -> None:
        for key in (USAGE_KEY, "NSBluetoothPeripheralUsageDescription"):
            for text in (USAGE_TEXT, "", " \n", 7, True, [USAGE_TEXT]):
                with self.subTest(key=key, text=text):
                    self.refuses_alone(self.app(**{key: text}), key)

    def test_a_background_mode_that_names_bluetooth_is_refused(self) -> None:
        self.passes(self.app(UIBackgroundModes=["audio"]))
        self.passes(self.app(UIBackgroundModes=[]))
        for modes in (
            ["bluetooth-central"],
            ["audio", "bluetooth-peripheral"],
            ["Bluetooth-Central"],
        ):
            with self.subTest(modes=modes):
                self.refuses(self.app(UIBackgroundModes=modes), "UIBackgroundModes names")

    def test_a_required_capability_that_names_bluetooth_is_refused(self) -> None:
        self.passes(self.app(UIRequiredDeviceCapabilities=["arm64", "metal"]))
        self.passes(self.app(UIRequiredDeviceCapabilities={"arm64": True, "metal": True}))
        self.passes(self.app(UIRequiredDeviceCapabilities=[]))
        self.passes(self.app(UIRequiredDeviceCapabilities={}))
        # A dictionary that sets the key false forbids the hardware, which is as much a requirement as true.
        for capabilities in (
            ["arm64", "bluetooth-le"],
            ["bluetooth-le"],
            ["Bluetooth-LE"],
            {"metal": True, "bluetooth-le": True},
            {"metal": True, "bluetooth-le": False},
            {"bluetooth-le": False},
            {"bluetooth-le": "no"},
            {"bluetooth-le": 0},
        ):
            with self.subTest(capabilities=capabilities):
                self.refuses_alone(
                    self.app(UIRequiredDeviceCapabilities=capabilities),
                    "UIRequiredDeviceCapabilities names",
                )

    def test_an_executable_that_loads_core_bluetooth_is_refused(self) -> None:
        radio = self.with_core_bluetooth()
        self.assertIn(self.CORE_BLUETOOTH.encode(), radio.read_bytes())
        self.refuses_alone(self.bundle(radio), f"Andarium: {self.HAS_BLUETOOTH}")
        self.refuses_alone(
            self.bundle(radio, framework=self.build("clean", CLEAN)),
            f"Andarium: {self.HAS_BLUETOOTH}",
        )
        self.refuses_alone(
            self.app_with(minimal.executable((self.CORE_BLUETOOTH, minimal.LOCAL_AUTHENTICATION))),
            f"Andarium: {self.HAS_BLUETOOTH}",
        )

    def test_a_framework_that_loads_core_bluetooth_is_refused_too(self) -> None:
        self.refuses_alone(
            self.bundle(self.build("clean", CLEAN), framework=self.with_core_bluetooth()),
            f"Runtime.framework/Runtime: {self.HAS_BLUETOOTH}",
        )

    def test_a_weak_load_command_is_refused_too(self) -> None:
        weak = self.build_weakly_loading(
            "weak-core-bluetooth", self.stub("core-bluetooth", self.CORE_BLUETOOTH)
        )
        listing = subprocess.run(
            ["xcrun", "otool", "-l", str(weak)],
            check=True,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        ).stdout
        self.assertIn("LC_LOAD_WEAK_DYLIB", listing)
        self.refuses_alone(self.bundle(weak), f"Andarium: {self.HAS_BLUETOOTH}")

    def test_a_dylib_beside_the_executable_is_refused_when_it_loads_core_bluetooth(self) -> None:
        # A debug build of the application keeps its code in Andarium.debug.dylib, which its executable loads.
        clean = self.build("clean", CLEAN)
        loader = self.build_loading(
            "debug-loader", self.stub("debug-dylib", "@rpath/Andarium.debug.dylib")
        )
        app = self.bundle(loader)
        shutil.copyfile(clean, app / "Andarium.debug.dylib")
        self.passes(app)
        app = self.bundle(loader)
        shutil.copyfile(self.with_core_bluetooth(), app / "Andarium.debug.dylib")
        self.refuses_alone(app, f"Andarium.debug.dylib: {self.HAS_BLUETOOTH}")

    def test_only_the_systems_core_bluetooth_by_its_install_name_is_refused(self) -> None:
        for index, name in enumerate(
            (
                "@rpath/CoreBluetooth.framework/CoreBluetooth",
                "@rpath/CoreBluetooth.framework/Helper.framework/Helper",
                "/System/Library/Frameworks/CoreBluetooth.framework/Helper.framework/Helper",
                "/Applications/Fixture.app/Frameworks/CoreBluetooth.framework/CoreBluetooth",
                "/usr/lib/CoreBluetooth.framework/CoreBluetooth",
                "@rpath/NotCoreBluetooth.framework/NotCoreBluetooth",
                "/System/Library/Frameworks/CoreBluetooth.framework/Versions/B/CoreBluetooth",
            )
        ):
            with self.subTest(name):
                like = self.stub(f"like-{index}", name)
                self.passes(self.bundle(self.build_loading(f"loading-like-{index}", like)))

    def test_the_versioned_install_name_of_the_framework_is_refused_too(self) -> None:
        versioned = self.stub(
            "versioned-core-bluetooth",
            "/System/Library/Frameworks/CoreBluetooth.framework/Versions/A/CoreBluetooth",
        )
        self.refuses_alone(
            self.bundle(self.build_loading("loading-versioned", versioned)),
            f"Andarium: {self.HAS_BLUETOOTH}",
        )

    def test_the_message_names_the_framework_and_the_key(self) -> None:
        app = self.app_with(minimal.executable((self.CORE_BLUETOOTH,)), **{USAGE_KEY: USAGE_TEXT})
        done = run(app)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("CoreBluetooth", done.stderr)
        self.assertIn(USAGE_KEY, done.stderr)


class FaceIdArchive(Libraries):
    """An archive carries what Face ID in Android needs: the usage text the application states in its Info.plist,
    and code that loads the system's LocalAuthentication."""

    NO_TEXT = f"has no {FACE_ID_KEY}"
    OTHER_TEXT = f"{FACE_ID_KEY} is not the text the application states for Face ID"
    NO_FRAMEWORK = "the application's code does not load LocalAuthentication.framework"

    def test_the_text_in_the_project_is_the_text_the_check_requires(self) -> None:
        project = (REPOSITORY / "Andarium/Andarium.xcodeproj/project.xcproj").read_text(
            encoding="utf-8"
        )
        prefix = f'"INFOPLIST_KEY_{FACE_ID_KEY}": "'
        texts = [
            line.strip().removeprefix(prefix).removesuffix('",')
            for line in project.splitlines()
            if line.strip().startswith(prefix)
        ]
        self.assertEqual(texts, [FACE_ID_TEXT] * 2, "the Debug and the Release configuration")
        self.passes(self.app())

    def test_a_usage_text_that_is_missing_is_refused(self) -> None:
        self.refuses_alone(self.app(**{FACE_ID_KEY: None}), self.NO_TEXT)

    def test_a_usage_text_that_is_not_the_one_the_application_states_is_refused(self) -> None:
        for text in (
            "",
            " ",
            "Fixture text of the Face ID prompt.",
            FACE_ID_TEXT + " ",
            FACE_ID_TEXT.rstrip("."),
            7,
            True,
            [FACE_ID_TEXT],
        ):
            with self.subTest(text=text):
                self.refuses_alone(self.app(**{FACE_ID_KEY: text}), self.OTHER_TEXT)

    def test_an_executable_that_does_not_load_local_authentication_is_refused(self) -> None:
        self.refuses_alone(
            self.app_with(minimal.executable((minimal.LIBSYSTEM,))), self.NO_FRAMEWORK
        )
        self.refuses_alone(
            self.bundle(self.build("no-face-id", CLEAN, face_id=False)), self.NO_FRAMEWORK
        )
        self.refuses_alone(
            self.bundle(
                self.build("no-face-id", CLEAN, face_id=False),
                framework=self.build("clean", CLEAN),
            ),
            self.NO_FRAMEWORK,
        )

    def test_only_the_systems_local_authentication_by_its_install_name_counts(self) -> None:
        for name in (
            "/usr/local/lib/LocalAuthentication.framework/LocalAuthentication",
            "@rpath/LocalAuthentication.framework/LocalAuthentication",
            "/System/Library/Frameworks/LocalAuthenticationEmbeddedUI.framework/LocalAuthenticationEmbeddedUI",
        ):
            with self.subTest(name=name):
                self.refuses_alone(
                    self.app_with(minimal.executable((minimal.LIBSYSTEM, name))), self.NO_FRAMEWORK
                )

    def test_a_framework_loaded_by_either_install_name_or_weakly_counts(self) -> None:
        plain = minimal.LOCAL_AUTHENTICATION
        versioned = plain.replace(
            "LocalAuthentication.framework/", "LocalAuthentication.framework/Versions/A/"
        )
        for name in (plain, versioned):
            with self.subTest(name=name):
                self.passes(self.app_with(minimal.executable((minimal.LIBSYSTEM, name))))
        weak = self.build(
            "weak-local-authentication",
            CLEAN,
            "-weak_framework",
            "LocalAuthentication",
            face_id=False,
        )
        self.passes(self.bundle(weak))

    def test_a_dylib_beside_the_executable_may_load_it(self) -> None:
        # A debug build of the application keeps its code in Andarium.debug.dylib, which its executable loads.
        loader = self.build("no-face-id", CLEAN, face_id=False)
        app = self.bundle(loader)
        shutil.copyfile(self.build("clean", CLEAN), app / "Andarium.debug.dylib")
        self.passes(app)
        app = self.bundle(loader)
        shutil.copyfile(loader, app / "Andarium.debug.dylib")
        self.refuses_alone(app, self.NO_FRAMEWORK)

    def test_a_file_this_check_cannot_read_is_left_to_the_other_checks(self) -> None:
        for name, code in (("a script", b"#!/bin/sh\nexit 0\n"), ("empty", b"")):
            with self.subTest(name):
                self.refuses_alone(self.app_with(code), "Andarium: is no Mach-O executable")


class MalformedApplications(Fixtures):
    """What the application's executable must be to be read at all: named by the Info.plist, in the bundle, a
    Mach-O whole to its header, whose load commands lie within it. Each case changes one field of a valid
    executable, and is refused for that reason alone."""

    HEADER = 32
    NO_MACH_O = "Andarium: is no Mach-O executable"

    def valid(self) -> bytearray:
        return bytearray(minimal.executable())

    def test_the_valid_executable_passes(self) -> None:
        self.passes(self.app())
        self.passes(self.app_with(minimal.executable(subtype=2)))

    def test_an_info_plist_that_names_no_executable_is_refused(self) -> None:
        for name in (None, "", 7, ["Andarium"], "a/Andarium"):
            with self.subTest(name=name):
                self.refuses_alone(self.app(CFBundleExecutable=name), "has no CFBundleExecutable")

    def test_an_executable_that_is_not_in_the_bundle_is_refused(self) -> None:
        self.refuses_alone(
            self.app(CFBundleExecutable="Missing"),
            "Missing: the executable that CFBundleExecutable names is not in",
        )
        app = self.app()
        (app / "Andarium").unlink()
        (app / "Andarium").mkdir()
        self.refuses_alone(app, "Andarium: the executable that CFBundleExecutable names is not in")

    def test_a_file_that_is_no_mach_o_is_no_executable(self) -> None:
        for name, code in (
            ("empty", b""),
            ("three bytes", b"abc"),
            ("a script", b"#!/bin/sh\nexit 0\n"),
            ("zeros", bytes(64)),
        ):
            with self.subTest(name):
                self.refuses_alone(self.app_with(code), self.NO_MACH_O)

    def test_an_executable_cut_short_of_its_header_is_refused(self) -> None:
        for length in (4, 5, 7, 8, 16, 31):
            with self.subTest(length=length):
                self.refuses_alone(
                    self.app_with(bytes(self.valid()[:length])),
                    "Andarium: is a Mach-O cut short of its header, which this check does not read",
                )
        # A universal header with no table.
        self.refuses_alone(
            self.app_with(struct.pack(">I", 0xCAFEBABE)),
            "Andarium: is a universal binary cut short of its header, which this check does not read",
        )

    def test_a_load_command_that_is_too_small_or_past_its_commands_ends_the_walk_with_a_refusal(
        self,
    ) -> None:
        total = struct.unpack_from("<I", self.valid(), 20)[0]
        for size in (0, 1, 7):
            with self.subTest(size=size):
                code = self.valid()
                struct.pack_into("<I", code, self.HEADER + 4, size)
                self.refuses_alone(
                    self.app_with(bytes(code)),
                    f"Andarium: is a Mach-O whose load command 0 has size {size}, outside its load commands",
                )
        for size in (total + 8, 0x7FFFFFFF, 0xFFFFFFFF):
            with self.subTest(size=size):
                code = self.valid()
                struct.pack_into("<I", code, self.HEADER + 4, size)
                self.refuses_alone(
                    self.app_with(bytes(code)),
                    f"Andarium: is a Mach-O whose load command 0 has size {size}, outside its load commands",
                )

    def test_more_commands_than_their_size_holds_ends_the_walk_with_a_refusal(self) -> None:
        total = struct.unpack_from("<I", self.valid(), 20)[0]
        for count in (total // 8 + 1, 1000, 0xFFFFFFFF):
            with self.subTest(count=count):
                code = self.valid()
                struct.pack_into("<I", code, 16, count)
                self.refuses_alone(
                    self.app_with(bytes(code)),
                    f"Andarium: is a Mach-O that claims {count} load commands in {total} bytes",
                )

    def test_load_commands_that_run_past_the_file_are_refused(self) -> None:
        code = self.valid()
        struct.pack_into("<I", code, 20, len(code))
        self.refuses_alone(self.app_with(bytes(code)), "Andarium: is a Mach-O whose")
        self.refuses_alone(self.app_with(bytes(code)), "bytes of load commands run past its slice")

    def test_a_command_the_header_counts_but_the_commands_do_not_hold_is_refused(self) -> None:
        # Three commands are counted and two are there: the walk reaches the end of the commands.
        code = self.valid()
        struct.pack_into("<I", code, 16, 3)
        self.refuses_alone(
            self.app_with(bytes(code)),
            "Andarium: is a Mach-O whose load command 2 lies past its load commands",
        )

    def test_a_library_name_that_lies_outside_its_command_is_refused(self) -> None:
        for offset in (0, 23, 4096, 0xFFFFFFFF):
            with self.subTest(offset=offset):
                code = self.valid()
                struct.pack_into("<I", code, self.HEADER + 8, offset)
                self.refuses_alone(
                    self.app_with(bytes(code)),
                    "Andarium: is a Mach-O with a load command that names a library outside itself",
                )
        # The last command is made too small; the one before it keeps its place.
        code = self.valid()
        last = self.HEADER + len(minimal.library_command(minimal.LIBSYSTEM))
        struct.pack_into("<I", code, last + 4, 16)
        self.refuses_alone(
            self.app_with(bytes(code)),
            "Andarium: is a Mach-O with a library load command too small to name a library",
        )

    def test_a_dylib_beside_the_executable_with_a_bad_load_command_is_refused_too(self) -> None:
        broken = self.valid()
        struct.pack_into("<I", broken, self.HEADER + 4, 0)
        app = self.app()
        (app / "Andarium.debug.dylib").write_bytes(bytes(broken))
        self.refuses_alone(
            app,
            "Andarium.debug.dylib: cannot be read (a Mach-O whose load command 0 has size 0, outside its load commands)",
        )
        app = self.app()
        (app / "Other.dylib").write_bytes(bytes(self.valid()[:20]))
        self.refuses_alone(app, "Other.dylib: cannot be read (a Mach-O cut short of its header)")


class TwoLevelImports(Libraries):
    """An embedded binary binds every import to the library that exports it: one linked in the flat
    namespace, or one with an import bound by dynamic lookup, makes dyld search every loaded image for
    its imports at the start of the application."""

    IMPORTS_LIBSYSTEM = "#include <unistd.h>\nint fixture(void) { return (int)getpid(); }\n"
    IMPORTS_NOTHING_THAT_EXISTS = (
        "int uml_unresolved_import(void);\nint fixture(void) { return uml_unresolved_import(); }\n"
    )
    IMPORTS_WEAKLY = (
        "extern int uml_unresolved_weak_import(void) __attribute__((weak));\n"
        "int fixture(void) { return uml_unresolved_weak_import ? uml_unresolved_weak_import() : 0; }\n"
    )
    FLAT = "is linked in the flat namespace (no MH_TWOLEVEL)"

    @classmethod
    def two_level(cls) -> Path:
        return cls.build("two-level", cls.IMPORTS_LIBSYSTEM)

    @classmethod
    def flat(cls) -> Path:
        return cls.build(
            "flat", cls.IMPORTS_LIBSYSTEM, "-Wl,-flat_namespace", "-Wl,-undefined,suppress"
        )

    @classmethod
    def looked_up(cls) -> Path:
        return cls.build(
            "looked-up", cls.IMPORTS_NOTHING_THAT_EXISTS, "-Wl,-undefined,dynamic_lookup"
        )

    @classmethod
    def looked_up_weakly(cls) -> Path:
        return cls.build("looked-up-weakly", cls.IMPORTS_WEAKLY, "-Wl,-undefined,dynamic_lookup")

    @staticmethod
    def listing(*command: str) -> str:
        return subprocess.run(
            ["xcrun", *command],
            check=True,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        ).stdout

    def test_the_fixtures_are_what_they_claim_to_be(self) -> None:
        self.assertRegex(self.listing("otool", "-hv", str(self.two_level())), r"\bTWOLEVEL\b")
        self.assertNotRegex(self.listing("otool", "-hv", str(self.flat())), r"\bTWOLEVEL\b")
        self.assertRegex(self.listing("otool", "-hv", str(self.looked_up())), r"\bTWOLEVEL\b")
        self.assertIn(
            "(dynamically looked up)", self.listing("nm", "-m", "-u", str(self.looked_up()))
        )
        self.assertIn("(from libSystem)", self.listing("nm", "-m", "-u", str(self.two_level())))

    def test_a_two_level_binary_passes_as_the_executable_and_as_a_framework(self) -> None:
        self.passes(self.bundle(self.two_level()))
        self.passes(self.bundle(self.build("clean", CLEAN), framework=self.two_level()))

    def test_a_binary_linked_in_the_flat_namespace_is_refused_in_the_executable_and_in_a_framework(
        self,
    ) -> None:
        self.refuses(self.bundle(self.flat()), f"Andarium: {self.FLAT}")
        self.refuses(
            self.bundle(self.build("clean", CLEAN), framework=self.flat()),
            f"Runtime.framework/Runtime: {self.FLAT}",
        )

    def test_an_import_bound_by_dynamic_lookup_is_refused_by_name_in_the_executable_and_in_a_framework(
        self,
    ) -> None:
        self.refuses(
            self.bundle(self.looked_up()),
            "Andarium: binds 1 imports by dynamic lookup, first: _uml_unresolved_import",
        )
        self.refuses(
            self.bundle(self.build("clean", CLEAN), framework=self.looked_up()),
            "Runtime.framework/Runtime: binds 1 imports by dynamic lookup, first: _uml_unresolved_import",
        )

    def test_a_weak_import_bound_by_dynamic_lookup_is_refused_too(self) -> None:
        self.assertIn("weak", self.listing("nm", "-m", "-u", str(self.looked_up_weakly())))
        self.refuses(
            self.bundle(self.looked_up_weakly()),
            "Andarium: binds 1 imports by dynamic lookup, first: _uml_unresolved_weak_import",
        )

    def test_a_dylib_beside_the_executable_is_read_too(self) -> None:
        # A debug build of the application keeps its code in Andarium.debug.dylib.
        for name, library, expect in (
            ("flat", self.flat(), self.FLAT),
            ("looked up", self.looked_up(), "binds 1 imports by dynamic lookup"),
        ):
            with self.subTest(name):
                app = self.bundle(self.build("clean", CLEAN))
                shutil.copyfile(library, app / "Andarium.debug.dylib")
                self.refuses(app, f"Andarium.debug.dylib: {expect}")
        app = self.bundle(self.build("clean", CLEAN))
        shutil.copyfile(self.two_level(), app / "Andarium.debug.dylib")
        self.passes(app)


class UniversalBinaries(Libraries):
    """A universal binary is read one architecture at a time, in either layout, and what the check
    cannot read is refused by name."""

    MARKER = b"KERNARIUM_AUDIO_OUTPUT"

    @classmethod
    def thin(
        cls,
        name: str,
        arch: str,
        guest: bool = False,
        marked: bool = False,
        bluetooth: bool = False,
        face_id: bool = True,
    ) -> Path:
        """A library for `arch` that names the setting in its host code (`marked`), or only in the guest
        section the runtime carries its kernel in (`guest`), or nowhere, and links CoreBluetooth only if
        `bluetooth` is True and LocalAuthentication unless `face_id` is False."""
        output = cls.libraries / f"lib{name}-{arch}.dylib"
        if not output.exists():
            source = cls.libraries / f"{name}-{arch}.c"
            source.write_text(SIMULATOR_SETTING if marked else CLEAN, encoding="utf-8")
            extra = []
            if guest:
                section = cls.libraries / f"{name}-{arch}.guest"
                section.write_bytes(b"\0UML_ROOTFS\0" + cls.MARKER + b"\0")
                extra = ["-Wl,-sectcreate,__TEXT,__uml_elf," + str(section)]
            tool(
                [
                    *(SDK_ARM64E if arch == "arm64e" else SDK),
                    "-dynamiclib",
                    str(source),
                    "-o",
                    str(output),
                    f"-Wl,-install_name,@rpath/{output.name}",
                    *(LINK_LOCAL_AUTHENTICATION if face_id else []),
                    *extra,
                    *(LINK_BLUETOOTH if bluetooth else []),
                ]
            )
        return output

    @classmethod
    def universal(cls, name: str, first: Path, second: Path, wide: bool = False) -> Path:
        output = cls.libraries / f"lib{name}.dylib"
        if not output.exists():
            tool(
                [
                    "xcrun",
                    "lipo",
                    "-create",
                    *(["-fat64"] if wide else []),
                    str(first),
                    str(second),
                    "-output",
                    str(output),
                ]
            )
        return output

    @staticmethod
    def architectures(path: Path) -> list[tuple[int, int]]:
        """The (offset, size) of each architecture of a universal file, read from its header."""
        data = path.read_bytes()
        wide = struct.unpack_from(">I", data, 0)[0] == 0xCAFEBABF
        count = struct.unpack_from(">I", data, 4)[0]
        found = []
        for index in range(count):
            if wide:
                _cpu, _sub, offset, size, _align, _reserved = struct.unpack_from(
                    ">IIQQII", data, 8 + 32 * index
                )
            else:
                _cpu, _sub, offset, size, _align = struct.unpack_from(
                    ">IIIII", data, 8 + 20 * index
                )
            found.append((offset, size))
        return found

    def in_second_architecture_only(self, path: Path) -> None:
        """The marker is in the file, and every copy of it is in the second architecture."""
        data = path.read_bytes()
        (_, _), (offset, size) = self.architectures(path)
        found = [at for at in range(len(data)) if data.startswith(self.MARKER, at)]
        self.assertTrue(
            found and all(offset <= at < offset + size for at in found), (found, offset, size)
        )

    def test_the_name_in_the_host_code_of_the_second_architecture_is_refused_in_either_layout(
        self,
    ) -> None:
        clean, marked = self.thin("clean", "arm64"), self.thin("marked", "arm64e", marked=True)
        for wide in (False, True):
            universal = self.universal(f"host-{wide}", clean, marked, wide)
            self.in_second_architecture_only(universal)
            with self.subTest(wide=wide):
                self.refuses(self.bundle(universal), "Andarium: carries KERNARIUM_AUDIO_OUTPUT")
                self.refuses(
                    self.bundle(self.build("clean", CLEAN), framework=universal),
                    "Runtime.framework/Runtime: carries KERNARIUM_AUDIO_OUTPUT",
                )

    def test_the_name_only_in_a_guest_section_of_the_second_architecture_is_not_the_hosts(
        self,
    ) -> None:
        clean, guest = self.thin("clean", "arm64"), self.thin("guest", "arm64e", guest=True)
        for wide in (False, True):
            universal = self.universal(f"guest-{wide}", clean, guest, wide)
            self.in_second_architecture_only(universal)
            with self.subTest(wide=wide):
                self.passes(self.bundle(universal))
                self.passes(self.bundle(self.build("clean", CLEAN), framework=universal))

    def test_the_name_in_the_first_architecture_is_read_as_before(self) -> None:
        clean, marked = self.thin("clean", "arm64e"), self.thin("marked", "arm64", marked=True)
        guest = self.thin("guest", "arm64", guest=True)
        for wide in (False, True):
            with self.subTest(wide=wide):
                self.refuses(
                    self.bundle(self.universal(f"first-host-{wide}", marked, clean, wide)),
                    "Andarium: carries KERNARIUM_AUDIO_OUTPUT",
                )
                self.passes(self.bundle(self.universal(f"first-guest-{wide}", guest, clean, wide)))

    def test_a_clean_universal_binary_passes_in_either_layout(self) -> None:
        clean, other = self.thin("clean", "arm64"), self.thin("clean", "arm64e")
        for wide in (False, True):
            with self.subTest(wide=wide):
                self.passes(self.bundle(self.universal(f"clean-{wide}", clean, other, wide)))

    def test_core_bluetooth_is_refused_in_any_slice_of_the_executable(self) -> None:
        bare, bare_e = self.thin("bare", "arm64"), self.thin("bare", "arm64e")
        radio = self.thin("radio", "arm64", bluetooth=True)
        radio_e = self.thin("radio", "arm64e", bluetooth=True)
        for wide in (False, True):
            with self.subTest(wide=wide):
                self.passes(self.bundle(self.universal(f"bare-both-{wide}", bare, bare_e, wide)))
                self.refuses_alone(
                    self.bundle(self.universal(f"radio-first-{wide}", radio, bare_e, wide)),
                    "Andarium: loads CoreBluetooth.framework in its arm64 slice",
                )
                self.refuses_alone(
                    self.bundle(self.universal(f"radio-last-{wide}", bare, radio_e, wide)),
                    "Andarium: loads CoreBluetooth.framework in its arm64e slice",
                )
                both = self.bundle(self.universal(f"radio-both-{wide}", radio, radio_e, wide))
                self.refuses(both, "Andarium: loads CoreBluetooth.framework in its arm64 slice")
                self.refuses(both, "Andarium: loads CoreBluetooth.framework in its arm64e slice")

    def test_local_authentication_is_required_in_every_slice_of_the_executable(self) -> None:
        bare, bare_e = self.thin("bare", "arm64"), self.thin("bare", "arm64e")
        plain = self.thin("no-face-id", "arm64", face_id=False)
        plain_e = self.thin("no-face-id", "arm64e", face_id=False)
        no_framework = "the application's code does not load LocalAuthentication.framework"
        for wide in (False, True):
            with self.subTest(wide=wide):
                self.passes(self.bundle(self.universal(f"face-id-both-{wide}", bare, bare_e, wide)))
                for name, first, second in (
                    ("first", plain, bare_e),
                    ("last", bare, plain_e),
                    ("neither", plain, plain_e),
                ):
                    self.refuses_alone(
                        self.bundle(self.universal(f"face-id-{name}-{wide}", first, second, wide)),
                        no_framework,
                    )

    def test_core_bluetooth_is_refused_in_any_slice_of_the_debug_dylib(self) -> None:
        bare, bare_e = self.thin("bare", "arm64"), self.thin("bare", "arm64e")
        radio_e = self.thin("radio", "arm64e", bluetooth=True)
        loader = self.build_loading(
            "debug-loader", self.stub("debug-dylib", "@rpath/Andarium.debug.dylib")
        )
        for wide in (False, True):
            with self.subTest(wide=wide):
                app = self.bundle(loader)
                shutil.copyfile(
                    self.universal(f"debug-bare-{wide}", bare, bare_e, wide),
                    app / "Andarium.debug.dylib",
                )
                self.passes(app)
                app = self.bundle(loader)
                shutil.copyfile(
                    self.universal(f"debug-one-{wide}", bare, radio_e, wide),
                    app / "Andarium.debug.dylib",
                )
                self.refuses_alone(
                    app,
                    "Andarium.debug.dylib: loads CoreBluetooth.framework in its arm64e slice",
                )

    def test_a_container_the_check_does_not_read_is_refused_by_name(self) -> None:
        thin = self.thin("clean", "arm64").read_bytes()
        pad = bytes(64)

        def one(cpu: int, offset: int, size: int, body: bytes) -> bytes:
            """A universal file of one architecture that the table says is at `offset`."""
            return (
                struct.pack(">IIIIIII", 0xCAFEBABE, 1, cpu, 0, offset, size, 14).ljust(
                    offset, b"\0"
                )
                + body
            )

        wrong = {
            "a static library archive": b"!<arch>\n" + pad,
            "a 32-bit Mach-O": bytes.fromhex("cefaedfe") + pad,
            "a 32-bit Mach-O of the other byte order": bytes.fromhex("feedface") + pad,
            "a 64-bit Mach-O of the other byte order": bytes.fromhex("feedfacf") + pad,
            "a universal binary of the other byte order": bytes.fromhex("bebafeca") + pad,
            "a 64-bit universal binary of the other byte order": bytes.fromhex("bfbafeca") + pad,
            "a universal binary of 0 architectures": struct.pack(">II", 0xCAFEBABE, 0) + pad,
            "a universal binary of 17 architectures": struct.pack(">II", 0xCAFEBABE, 17) + pad * 20,
            "a universal binary whose architecture table is cut short": struct.pack(
                ">II", 0xCAFEBABF, 2
            )
            + bytes(40),
            "a universal binary whose architecture 0 lies outside the file": one(
                0x0100000C, 4096, len(thin), pad
            ),
            "a universal binary whose architecture 0 is not a 64-bit Mach-O": one(
                0x0100000C, 128, 64, bytes(64)
            ),
            "a universal binary with no arm64 architecture": one(0x01000007, 128, len(thin), thin),
        }
        for index, (name, content) in enumerate(wrong.items()):
            broken = self.libraries / f"broken-{index}.bin"
            broken.write_bytes(content)
            with self.subTest(name):
                self.refuses(
                    self.bundle(broken), f"Andarium: is {name}, which this check does not read"
                )
                self.refuses(
                    self.bundle(self.build("clean", CLEAN), framework=broken),
                    f"Runtime.framework/Runtime: is {name}, which this check does not read",
                )

    def test_a_framework_that_is_no_mach_o_at_all_is_left_to_the_other_checks(self) -> None:
        text = self.libraries / "script.sh"
        text.write_bytes(b"#!/bin/sh\nexit 0\n")
        self.passes(self.bundle(self.build("clean", CLEAN), framework=text))


def running_as_root() -> bool:
    """Whether this run is root's, for which a file whose mode is 0 is readable all the same."""
    import os

    return os.geteuid() == 0


class BackgroundModes(Libraries):
    """The AltStore build has no background mode: no Info.plist of its archive declares a background key, no
    Mach-O file of it loads AVKit (the Picture in Picture window), MediaPlayer (the Now Playing card), CallKit (the
    call probe) or BackgroundTasks, names a type of those surfaces or the system's side of them, and none of its
    string tables holds their words. Release and Debug carry the mode and the surfaces, so the same bundles pass
    for them."""

    ALTSTORE = ("--configuration", "AltStore")
    AVKIT = "/System/Library/Frameworks/AVKit.framework/AVKit"
    MEDIA_PLAYER = "/System/Library/Frameworks/MediaPlayer.framework/MediaPlayer"
    CALLKIT = "/System/Library/Frameworks/CallKit.framework/CallKit"
    BACKGROUND_TASKS = "/System/Library/Frameworks/BackgroundTasks.framework/BackgroundTasks"
    LC_LOAD_WEAK_DYLIB = 0x80000018
    LC_REEXPORT_DYLIB = 0x8000001F
    KEYS = (
        "UIBackgroundModes",
        "WKBackgroundModes",
        "BGTaskSchedulerPermittedIdentifiers",
        "NSLocationAlwaysAndWhenInUseUsageDescription",
        "NSLocationAlwaysUsageDescription",
    )
    # The types of the window, the card, the choice and the call probe, as the AltStore build's source names them.
    TYPES = (
        "AlbumArtImage",
        "AudioActivityBridge",
        "AudioCushionLaunch",
        "AudioSessionObserver",
        "BackgroundModeRow",
        "BackgroundModesLaunch",
        "BackgroundQoSLaunch",
        "BackgroundSection",
        "BackgroundWords",
        "GuestPictureInPicture",
        "LiveCallProbe",
        "MediaBridgeChannel",
        "MediaChannel",
        "MediaMinuteSync",
        "NowPlayingCenter",
        "PictureInPictureFeed",
        "PictureInPictureWindow",
        "RemoteCommandSurface",
        "StoredMediaApps",
        "SystemNowPlayingInfo",
        "SystemRemoteCommands",
    )
    # What a binary that uses the system's side of those surfaces names.
    SYSTEM_NAMES = (
        "AVPictureInPictureController",
        "BGTaskScheduler",
        "CXCallObserver",
        "MPNowPlayingInfoCenter",
        "MPRemoteCommandCenter",
        "beginReceivingRemoteControlEvents",
    )

    @staticmethod
    def loading(*libraries: str) -> bytes:
        """A minimal executable that loads what an application's code loads (libSystem and LocalAuthentication)
        and `libraries`."""
        return minimal.executable((minimal.LIBSYSTEM, minimal.LOCAL_AUTHENTICATION, *libraries))

    def altstore_passes(self, app: Path, *options: str) -> None:
        done = run(app, *self.ALTSTORE, *options)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def altstore_refuses(self, app: Path, expect: str, *options: str) -> None:
        done = run(app, *self.ALTSTORE, *options)
        self.assertNotEqual(done.returncode, 0, done.stdout)
        self.assertIn(expect, done.stderr)
        self.assertNotIn("Traceback", done.stderr)

    def every_configuration_passes(self, app: Path) -> None:
        self.passes(app)
        for configuration in ("Debug", "Release", "AltStore"):
            with self.subTest(configuration=configuration):
                done = run(app, "--configuration", configuration)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def release_and_debug_pass(self, app: Path) -> None:
        self.passes(app)
        for configuration in ("Debug", "Release"):
            with self.subTest(configuration=configuration):
                done = run(app, "--configuration", configuration)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_a_bundle_with_no_mode_and_no_surface_passes_every_configuration(self) -> None:
        self.every_configuration_passes(self.app())

    def test_the_key_in_info_plist_is_refused_for_altstore_whatever_it_lists(self) -> None:
        for modes in (["audio"], [], ["audio", "fetch"], "audio", ["picture-in-picture"], {}, 0):
            with self.subTest(modes=modes):
                app = self.app(UIBackgroundModes=modes)
                self.altstore_refuses(app, "Info.plist: declares UIBackgroundModes")
                self.release_and_debug_pass(app)

    def test_the_configuration_is_a_known_one(self) -> None:
        done = run(self.app(), "--configuration", "Altstore")
        self.assertEqual(done.returncode, 2, done.stdout)
        self.assertIn("invalid choice", done.stderr)
        done = run(self.app(UIBackgroundModes=["audio"]))
        self.assertEqual(done.returncode, 0, "no configuration is Release's rule: " + done.stderr)

    def test_a_load_command_for_avkit_or_mediaplayer_is_refused_for_altstore(self) -> None:
        for library in (
            self.AVKIT,
            self.MEDIA_PLAYER,
            "/System/Library/Frameworks/AVKit.framework/Versions/A/AVKit",
            "@rpath/MediaPlayer.framework/MediaPlayer",
        ):
            code = self.loading(library)
            with self.subTest(library=library):
                app = self.app_with(code)
                self.altstore_refuses(
                    app, f"Andarium: loads {library}, which only the background modes need"
                )
                self.release_and_debug_pass(app)

    def test_a_weak_or_reexported_load_command_is_refused_as_well(self) -> None:
        for command in (self.LC_LOAD_WEAK_DYLIB, self.LC_REEXPORT_DYLIB):
            code = bytearray(minimal.executable())
            extra = minimal.library_command(self.AVKIT, command)
            code[16:20] = struct.pack("<I", struct.unpack_from("<I", code, 16)[0] + 1)
            code[20:24] = struct.pack("<I", struct.unpack_from("<I", code, 20)[0] + len(extra))
            code += extra
            with self.subTest(command=hex(command)):
                self.altstore_refuses(self.app_with(bytes(code)), "loads " + self.AVKIT)

    def test_the_load_of_another_library_whose_name_is_alike_is_no_load_of_the_frameworks(
        self,
    ) -> None:
        code = self.loading(
            "/System/Library/Frameworks/AVFoundation.framework/AVFoundation",
            "/System/Library/Frameworks/MediaToolbox.framework/MediaToolbox",
            "@rpath/NotAVKit.framework/NotAVKit",
            "/usr/lib/libAVKit.dylib",
        )
        self.altstore_passes(self.app_with(code))

    def test_a_framework_that_links_avkit_or_mediaplayer_is_refused_for_altstore(self) -> None:
        # What the system's compiler writes for -framework: the install name of the real framework.
        clean = self.build("clean", CLEAN)
        for framework in ("AVKit", "MediaPlayer"):
            linked = self.build(f"links-{framework.lower()}", CLEAN, "-framework", framework)
            with self.subTest(framework=framework):
                app = self.bundle(clean, framework=linked)
                self.altstore_refuses(
                    app,
                    f"Runtime.framework/Runtime: loads /System/Library/Frameworks/{framework}.framework/",
                )
                self.release_and_debug_pass(app)
                self.altstore_passes(self.bundle(clean, framework=clean))
                self.altstore_refuses(
                    self.bundle(linked), f"Andarium: loads /System/Library/Frameworks/{framework}"
                )

    def test_the_debug_dylib_of_the_application_is_read_like_the_executable(self) -> None:
        for name, code, expect in (
            (
                "AVKit",
                minimal.executable((minimal.LIBSYSTEM, self.AVKIT)),
                "Andarium.debug.dylib: loads",
            ),
            (
                "name",
                minimal.executable() + b"\0NowPlayingCenter\0",
                "Andarium.debug.dylib: carries the type",
            ),
        ):
            app = self.app()
            (app / "Andarium.debug.dylib").write_bytes(code)
            with self.subTest(name):
                self.altstore_refuses(app, expect)
                self.release_and_debug_pass(app)

    def test_the_name_of_a_type_of_the_surfaces_in_the_code_is_refused_for_altstore(self) -> None:
        for name in self.TYPES:
            # As a C string and as the length-prefixed name a Swift symbol or type reference carries it.
            for carried in (f"\0{name}\0", f"$s8Andarium{len(name)}{name}C"):
                code = minimal.executable() + carried.encode()
                with self.subTest(name=name, carried=carried):
                    app = self.app_with(code)
                    self.altstore_refuses(
                        app, f"Andarium: carries the type {name} of the background modes"
                    )
                    self.release_and_debug_pass(app)

    def test_the_system_names_of_the_surfaces_are_refused_for_altstore(self) -> None:
        for name in self.SYSTEM_NAMES:
            # As a string or a selector, and as the symbol of the class the Objective-C runtime links.
            for carried in (f"\0{name}\0", f"\0_OBJC_CLASS_$_{name}\0"):
                code = minimal.executable() + carried.encode()
                with self.subTest(name=name, carried=carried):
                    app = self.app_with(code)
                    self.altstore_refuses(
                        app, f"Andarium: carries {name}, the system's side of the background modes"
                    )
                    self.release_and_debug_pass(app)

    def test_a_name_inside_a_longer_word_is_refused_and_a_near_miss_is_not(self) -> None:
        self.altstore_refuses(
            self.app_with(minimal.executable() + b"\0LiveMediaChannelState\0"),
            "carries the type MediaChannel",
        )
        near = b"\0NowPlaying\0Center\0Media Channel\0nowplayingcenter\0MediaChanne1\0Picture\0InPicture\0"
        self.altstore_passes(self.app_with(minimal.executable() + near))

    def test_the_name_in_a_guest_section_is_not_host_code_and_the_name_in_a_framework_is(
        self,
    ) -> None:
        # A guest section carries what was built elsewhere: the names of the types are the host's.
        guest = self.libraries / "guest-types.bin"
        guest.write_bytes(b"\0UML_ROOTFS\0NowPlayingCenter\0")
        carrier = self.build(
            "carrier-types", CLEAN, "-Wl,-sectcreate,__TEXT,__uml_elf," + str(guest)
        )
        self.assertIn(b"NowPlayingCenter", carrier.read_bytes())
        self.altstore_passes(self.bundle(self.build("clean", CLEAN), framework=carrier))
        self.altstore_passes(self.bundle(carrier))
        # The framework's own code is read like the executable's.
        named = self.build(
            "framework-names", 'const char *fixture(void) { return "NowPlayingCenter"; }\n'
        )
        app = self.bundle(self.build("clean", CLEAN), framework=named)
        self.altstore_refuses(
            app,
            "Runtime.framework/Runtime: carries the type NowPlayingCenter of the background modes",
        )
        self.release_and_debug_pass(app)

    def mixed_with_debug_map(self, name: str, work_name: str) -> Path:
        """A universal library of an arm64 and an arm64e slice, each linked from an object compiled with -g in
        `work_name` below the fixtures' directory, so that the debug map of each slice names the object there."""
        output = self.libraries / f"lib{name}.dylib"
        if not output.exists():
            work = self.libraries / work_name
            work.mkdir(parents=True, exist_ok=True)
            slices = []
            for arch, compiler in (("arm64", SDK), ("arm64e", SDK_ARM64E)):
                source = work / f"{name}-{arch}.c"
                source.write_text(CLEAN, encoding="utf-8")
                tool([*compiler, "-g", "-c", str(source), "-o", str(work / f"{name}-{arch}.o")])
                part = self.libraries / f"lib{name}-{arch}.dylib"
                tool(
                    [
                        *compiler,
                        "-dynamiclib",
                        str(work / f"{name}-{arch}.o"),
                        "-o",
                        str(part),
                        f"-Wl,-install_name,@rpath/{output.name}",
                        *LINK_LOCAL_AUTHENTICATION,
                    ]
                )
                slices.append(str(part))
            tool(["xcrun", "lipo", "-create", *slices, "-output", str(output)])
            assert output.read_bytes().count(f"/{work_name}/".encode()) >= 2, (
                "the debug map of each slice names its object under the directory"
            )
        return output

    def test_a_name_in_a_debug_map_only_is_no_trace_of_the_surfaces(self) -> None:
        # A build with a debug map names the object files of the sources that compile to nothing (a Debug
        # build's GuestPictureInPicture.o), and Xcode strips the map when it archives: only a name that the
        # code itself carries counts.
        mapped = self.build_with_debug_map(
            "mapped-types", "/derived/NowPlayingCenter-build/src", "derived/NowPlayingCenter-build"
        )
        self.assertIn(b"NowPlayingCenter-build", mapped.read_bytes())
        self.altstore_passes(self.bundle(mapped))
        carried = self.build_with_debug_map(
            "mapped-types-code",
            None,
            "derived/Other-build",
            source='const char *fixture(void) { return "NowPlayingCenter"; }\n',
        )
        self.altstore_refuses(
            self.bundle(carried),
            "Andarium: carries the type NowPlayingCenter of the background modes",
        )

    def test_the_debug_map_of_every_slice_is_no_trace_of_the_surfaces(self) -> None:
        universal = self.mixed_with_debug_map("mapped-universal", "derived/NowPlayingCenter-build")
        # The check's other rules find the build directory in the second slice's map (an application's
        # executable is a thin file, and Xcode strips its map); the types of the surfaces are not found there.
        done = run(self.bundle(universal), *self.ALTSTORE)
        self.assertNotIn("carries the type", done.stderr)
        self.assertNotIn("the system's side", done.stderr)
        self.assertNotIn("Traceback", done.stderr)

    def test_the_string_tables_and_the_release_notes_of_the_surfaces_are_refused_for_altstore(
        self,
    ) -> None:
        for relative in (
            "en.lproj/Background.strings",
            "ja.lproj/Background.strings",
            "Base.lproj/Background.stringsdict",
            "es.lproj/WhatsNewBackground.strings",
            "WhatsNewBackground.json",
            "Resources/WhatsNewBackground.json",
        ):
            app = self.app()
            (app / relative).parent.mkdir(parents=True, exist_ok=True)
            (app / relative).write_text("{}")
            with self.subTest(relative=relative):
                self.altstore_refuses(app, f"{relative}: a string table or release-note file")
                self.release_and_debug_pass(app)

    def test_the_tables_that_stay_are_no_trouble(self) -> None:
        app = self.app()
        for relative in (
            "en.lproj/Localizable.strings",
            "en.lproj/WhatsNew.strings",
            "WhatsNew.json",
            "en.lproj/BackgroundNotes.strings",
            "en.lproj/NotBackground.strings",
        ):
            (app / relative).parent.mkdir(parents=True, exist_ok=True)
            (app / relative).write_text("{}")
        (app / "en.lproj" / "Background.strings.d").mkdir()
        self.altstore_passes(app)

    # --- every Info.plist of the bundle

    def test_every_background_key_is_refused_in_the_applications_info_plist(self) -> None:
        for key in self.KEYS:
            for value in (["audio"], [], "yes", {}, 0, True):
                with self.subTest(key=key, value=value):
                    app = self.app(**{key: value})
                    self.altstore_refuses(app, f"Info.plist: declares {key}")
                    self.release_and_debug_pass(app)

    def test_every_info_plist_of_the_bundle_is_read_wherever_it_is(self) -> None:
        for relative in (
            "Frameworks/Runtime.framework/Info.plist",
            "PlugIns/Widget.appex/Info.plist",
            "PlugIns/Widget.appex/Frameworks/Inner.framework/Info.plist",
            "Resources/Bundle.bundle/Info.plist",
        ):
            for key in self.KEYS:
                app = self.app()
                path = app / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(
                    plistlib.dumps({"CFBundleIdentifier": "org.example.Nested", key: ["audio"]})
                )
                with self.subTest(relative=relative, key=key):
                    self.altstore_refuses(app, f"{relative}: declares {key}")
                    self.release_and_debug_pass(app)
        clean = self.app()
        nested = clean / "PlugIns" / "Widget.appex"
        nested.mkdir(parents=True)
        (nested / "Info.plist").write_bytes(
            plistlib.dumps({"CFBundleIdentifier": "org.example.Widget"})
        )
        self.altstore_passes(clean)

    def test_an_info_plist_that_cannot_be_read_is_refused_for_altstore(self) -> None:
        app = self.app()
        (app / "PlugIns" / "Widget.appex").mkdir(parents=True)
        (app / "PlugIns" / "Widget.appex" / "Info.plist").write_bytes(b"not a property list")
        self.altstore_refuses(
            app, "PlugIns/Widget.appex/Info.plist: cannot be read as a property list"
        )
        self.release_and_debug_pass(app)

    # --- every Mach-O file of the bundle

    def test_a_load_command_for_callkit_or_backgroundtasks_is_refused_for_altstore(self) -> None:
        for library in (
            self.CALLKIT,
            self.BACKGROUND_TASKS,
            "/System/Library/Frameworks/CallKit.framework/Versions/A/CallKit",
            "@rpath/BackgroundTasks.framework/BackgroundTasks",
        ):
            code = self.loading(library)
            with self.subTest(library=library):
                app = self.app_with(code)
                self.altstore_refuses(
                    app, f"Andarium: loads {library}, which only the background modes need"
                )
                self.release_and_debug_pass(app)

    def test_a_framework_that_links_callkit_or_backgroundtasks_is_refused_for_altstore(
        self,
    ) -> None:
        clean = self.build("clean", CLEAN)
        for framework in ("CallKit", "BackgroundTasks"):
            linked = self.build(f"links-{framework.lower()}", CLEAN, "-framework", framework)
            with self.subTest(framework=framework):
                app = self.bundle(clean, framework=linked)
                self.altstore_refuses(
                    app,
                    f"Runtime.framework/Runtime: loads /System/Library/Frameworks/{framework}.framework/",
                )
                self.release_and_debug_pass(app)

    def test_every_mach_o_file_of_the_bundle_is_read_wherever_it_is(self) -> None:
        linked = self.build("links-callkit", CLEAN, "-framework", "CallKit")
        named = self.build(
            "carrier-names",
            'const char *fixture(void) { return "AVPictureInPictureController"; }\n',
        )
        for relative in (
            "PlugIns/Widget.appex/Widget",
            "Frameworks/Inner.framework/Inner",
            "Frameworks/Runtime.framework/Nested/Deep",
            "Resources/blob.bin",
            "libextra.dylib",
        ):
            with self.subTest(relative=relative):
                app = self.app()
                path = app / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(linked, path)
                self.altstore_refuses(
                    app, f"{relative}: loads /System/Library/Frameworks/CallKit.framework/"
                )
                self.release_and_debug_pass(app)
                other = self.app()
                path = other / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(named, path)
                self.altstore_refuses(
                    other, f"{relative}: carries AVPictureInPictureController, the system's side"
                )
                self.release_and_debug_pass(other)

    def test_a_file_that_is_no_mach_o_is_not_read_as_one(self) -> None:
        app = self.app()
        (app / "Resources").mkdir()
        # The names and the frameworks as text, and bytes that begin like nothing this check reads.
        (app / "Resources" / "notes.txt").write_text(
            "NowPlayingCenter AVKit.framework CallKit.framework"
        )
        (app / "Resources" / "data.bin").write_bytes(b"\0\1\2NowPlayingCenter\0")
        (app / "Resources" / "empty").write_bytes(b"")
        (app / "Resources" / "short").write_bytes(b"\xcf")
        self.altstore_passes(app)

    def test_a_container_the_check_does_not_read_is_refused_for_altstore_wherever_it_is(
        self,
    ) -> None:
        for relative, head in (
            ("Frameworks/Old.framework/Old", bytes.fromhex("cefaedfe") + bytes(60)),
            ("Resources/libold.a", b"!<arch>\n" + bytes(60)),
            ("PlugIns/Widget.appex/Widget", struct.pack(">II", 0xCAFEBABE, 99) + bytes(60)),
        ):
            with self.subTest(relative=relative):
                app = self.app()
                path = app / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(head)
                self.altstore_refuses(app, f"{relative}: is ")
                self.altstore_refuses(app, "which this check does not read")
                self.release_and_debug_pass(app)

    @unittest.skipIf(running_as_root(), "a file the owner cannot read is readable to root")
    def test_a_file_that_cannot_be_read_is_refused_for_altstore_wherever_it_is(self) -> None:
        for relative in ("Frameworks/Locked.framework/Locked", "Resources/locked.bin"):
            with self.subTest(relative=relative):
                app = self.app()
                path = app / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                # Its first bytes cannot be read, so nothing says whether it is a Mach-O: it is a finding.
                path.write_bytes(minimal.executable())
                path.chmod(0)
                self.addCleanup(path.chmod, 0o600)
                self.altstore_refuses(app, f"{relative}: cannot be read")
                self.release_and_debug_pass(app)

    def mixed(
        self,
        name: str,
        arm64: tuple[str, ...] = (),
        arm64e: tuple[str, ...] = (),
        arm64_source: str = CLEAN,
        arm64e_source: str = CLEAN,
    ) -> Path:
        """A universal library of an arm64 and an arm64e slice, each of its own source and linked with its own
        options; both link LocalAuthentication, as the application's code does."""
        output = self.libraries / f"lib{name}.dylib"
        if not output.exists():
            slices = []
            for arch, compiler, source, extra in (
                ("arm64", SDK, arm64_source, arm64),
                ("arm64e", SDK_ARM64E, arm64e_source, arm64e),
            ):
                part = self.libraries / f"lib{name}-{arch}.dylib"
                (self.libraries / f"{name}-{arch}.c").write_text(source, encoding="utf-8")
                tool(
                    [
                        *compiler,
                        "-dynamiclib",
                        str(self.libraries / f"{name}-{arch}.c"),
                        "-o",
                        str(part),
                        f"-Wl,-install_name,@rpath/{output.name}",
                        *extra,
                        *LINK_LOCAL_AUTHENTICATION,
                    ]
                )
                slices.append(str(part))
            tool(["xcrun", "lipo", "-create", *slices, "-output", str(output)])
        return output

    def test_every_slice_of_a_universal_file_is_read_for_the_frameworks(self) -> None:
        for name, slice_name, first, second in (
            ("avkit-first", "arm64", ("-framework", "AVKit"), ()),
            ("callkit-second", "arm64e", (), ("-framework", "CallKit")),
            ("mediaplayer-second", "arm64e", (), ("-framework", "MediaPlayer")),
            ("tasks-second", "arm64e", (), ("-framework", "BackgroundTasks")),
        ):
            universal = self.mixed(f"load-{name}", first, second)
            with self.subTest(name=name):
                for app in (
                    self.bundle(universal),
                    self.bundle(self.build("clean", CLEAN), framework=universal),
                ):
                    self.altstore_refuses(
                        app, f" in its {slice_name} slice, which only the background modes need"
                    )
                    self.release_and_debug_pass(app)
        clean = self.mixed("load-nothing")
        self.altstore_passes(self.bundle(clean))

    def test_every_slice_of_a_universal_file_is_read_for_the_names(self) -> None:
        for slice_name, source_arm64, source_arm64e in (
            ("arm64", 'const char *fixture(void) { return "LiveCallProbe"; }\n', CLEAN),
            ("arm64e", CLEAN, 'const char *fixture(void) { return "LiveCallProbe"; }\n'),
        ):
            universal = self.mixed(
                f"name-{slice_name}", arm64_source=source_arm64, arm64e_source=source_arm64e
            )
            with self.subTest(slice=slice_name):
                app = self.bundle(universal)
                self.altstore_refuses(
                    app, "Andarium: carries the type LiveCallProbe of the background modes"
                )
                self.release_and_debug_pass(app)
        # A name that only a guest section carries, in either slice, is not the host's.
        guest = self.libraries / "guest-universal.bin"
        guest.write_bytes(b"\0UML_ROOTFS\0LiveCallProbe\0")
        section = "-Wl,-sectcreate,__TEXT,__uml_elf," + str(guest)
        self.altstore_passes(self.bundle(self.mixed("guest-both", (section,), (section,))))

    # --- the words of the surfaces, by what the bundle's tables hold

    WORDS = ("Fixture setting title", "Fixture setting sentence.")

    def sources(
        self, words: tuple[str, ...] = WORDS, ids: tuple[str, ...] = ("fixture-note",)
    ) -> Path:
        """A directory of the shape of Andarium/ that names `words` as the strings of its catalogs and `ids` as
        the entries of its release notes."""
        import json

        root = self.root / f"sources-{self.count}"
        self.count += 1
        (root / "Localization").mkdir(parents=True)
        (root / "Andarium" / "Shared").mkdir(parents=True)
        catalog = {
            "sourceLanguage": "en",
            "version": "1.0",
            "strings": {word: {} for word in words},
        }
        for name in ("Background", "WhatsNewBackground"):
            (root / "Localization" / f"{name}.xcstrings").write_text(json.dumps(catalog))
        notes = [
            {
                "build": 19,
                "after": "screen-area",
                "entries": [
                    {
                        "id": note,
                        "title": "Fixture title",
                        "text": "Fixture text.",
                        "symbol": "star",
                    }
                    for note in ids
                ],
            }
        ]
        (root / "Andarium" / "Shared" / "WhatsNewBackground.json").write_text(json.dumps(notes))
        return root

    def table(self, app: Path, relative: str, content: bytes | str) -> None:
        path = app / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, str):
            path.write_text(content, encoding="utf-8")
        else:
            path.write_bytes(content)

    def test_a_table_that_holds_a_word_of_the_surfaces_is_refused_whatever_it_is_called(
        self,
    ) -> None:
        word = self.WORDS[0]
        binary = lambda table: plistlib.dumps(table, fmt=plistlib.FMT_BINARY)  # noqa: E731
        tables = {
            "en.lproj/Localizable.strings": binary({word: word}),
            "es.lproj/Localizable.strings": binary({"Another key": word}),
            "en.lproj/Localizable.stringsdict": binary(
                {word: {"NSStringLocalizedFormatKey": "%#@n@"}}
            ),
            "Resources/Words.loctable": binary({"en": {word: word}, "LocProvenance": {}}),
            "Resources/Plain.strings": plistlib.dumps({word: "x"}),
            "Resources/Text.strings": f'/* c */\n"{word}" = "x";\n',
            "Resources/Utf16.strings": f'"{word}" = "x";\n'.encode("utf-16"),
            "Resources/Notes.json": f'[{{"id": "x", "text": "{word}"}}]',
            "Resources/Nested/Deeper/Table.strings": binary({word: word}),
        }
        for relative, content in tables.items():
            app = self.app()
            self.table(app, relative, content)
            with self.subTest(relative=relative):
                self.altstore_refuses(
                    app,
                    f"{relative}: holds words of the background modes",
                    "--sources",
                    str(self.sources()),
                )
                self.release_and_debug_pass(app)

    def test_the_second_word_and_the_release_note_ids_are_words_too(self) -> None:
        sources = self.sources(ids=("fixture-note",))
        for word in (self.WORDS[1], "fixture-note", "Fixture title", "Fixture text."):
            app = self.app()
            self.table(
                app,
                "en.lproj/Localizable.strings",
                plistlib.dumps({word: "x"}, fmt=plistlib.FMT_BINARY),
            )
            with self.subTest(word=word):
                self.altstore_refuses(
                    app,
                    "en.lproj/Localizable.strings: holds words of the background modes",
                    "--sources",
                    str(sources),
                )
        # The fields of the notes that are not words, and the entry they follow, are the notes' own.
        app = self.app()
        self.table(
            app,
            "WhatsNew.json",
            '[{"build": 19, "after": "screen-area", "entries": [{"id": "screen-area", "symbol": "star"}]}]',
        )
        self.altstore_passes(app, "--sources", str(sources))

    def test_a_table_of_other_words_is_no_trouble(self) -> None:
        sources = self.sources()
        app = self.app()
        binary = plistlib.dumps(
            {"Fixture setting": "x", "Another setting sentence": "y", "id": "z"},
            fmt=plistlib.FMT_BINARY,
        )
        for relative, content in {
            "en.lproj/Localizable.strings": binary,
            "en.lproj/Localizable.stringsdict": binary,
            "en.lproj/WhatsNew.strings": '"Fixture setting title and more" = "x";\n',
            "en.lproj/Broken.strings": b"\xff\xfe\x00 not a table",
            "WhatsNew.json": '[{"id": "fixture", "title": "Fixture setting", "text": "Fixture"}]',
            "Resources/Empty.json": "{}",
            "Resources/Plain.json": '"just a string"',
            "Resources/Deep.json": "[" * 5000,
            "Resources/Words.txt": f'"{self.WORDS[0]}"',
        }.items():
            self.table(app, relative, content)
        self.altstore_passes(app, "--sources", str(sources))

    @unittest.skipIf(running_as_root(), "a file the owner cannot read is readable to root")
    def test_a_table_that_cannot_be_read_is_refused_for_altstore_only(self) -> None:
        app = self.app()
        self.table(app, "en.lproj/Locked.strings", '"Anything" = "x";\n')
        locked = app / "en.lproj" / "Locked.strings"
        locked.chmod(0)
        self.addCleanup(locked.chmod, 0o600)
        self.altstore_refuses(
            app, "en.lproj/Locked.strings: cannot be read", "--sources", str(self.sources())
        )
        self.release_and_debug_pass(app)

    def test_a_link_to_a_table_is_not_read_through_and_the_table_is_read_where_it_is(self) -> None:
        sources = self.sources()
        app = self.app()
        (app / "en.lproj").mkdir()
        (app / "en.lproj" / "Gone.strings").symlink_to(self.root / "nowhere.strings")
        self.altstore_passes(app, "--sources", str(sources))
        outside = self.root / "outside.strings"
        outside.write_text(f'"{self.WORDS[0]}" = "x";\n', encoding="utf-8")
        (app / "en.lproj" / "Outside.strings").symlink_to(outside)
        self.altstore_passes(app, "--sources", str(sources))

    def test_a_catalog_left_in_the_bundle_is_read_by_what_it_holds(self) -> None:
        import json

        # Xcode compiles a catalog to its tables, but a file of the form that stays is held to the same words:
        # the texts it holds for a language, as the parser reads them.
        app = self.app()
        catalog = {
            "sourceLanguage": "en",
            "strings": {"key": {"localizations": {"en": {"stringUnit": {"value": self.WORDS[0]}}}}},
            "version": "1.0",
        }
        self.table(app, "Resources/Other.xcstrings", json.dumps(catalog))
        self.altstore_refuses(
            app,
            "Resources/Other.xcstrings: holds words of the background modes",
            "--sources",
            str(self.sources()),
        )
        self.release_and_debug_pass(app)

    def test_the_words_of_a_json_table_are_its_values_as_the_parser_reads_them(self) -> None:
        import json

        sources = self.sources(words=("Caf\u00e9 setting",))
        # The escapes of a JSON text are read, so that a word with an accent or in another script is found.
        app = self.app()
        self.table(app, "Resources/Notes.json", json.dumps({"text": "Caf\u00e9 setting"}))
        self.assertIn("\\u00e9", (app / "Resources" / "Notes.json").read_text(encoding="utf-8"))
        self.altstore_refuses(
            app,
            "Resources/Notes.json: holds words of the background modes",
            "--sources",
            str(sources),
        )
        # A field of a document is named, not worded: it is no word of the surfaces when it spells one.
        app = self.app()
        self.table(app, "Resources/Notes.json", json.dumps({"Fixture title": "Another sentence"}))
        self.altstore_passes(app, "--sources", str(self.sources()))

    def test_the_words_of_the_real_catalogs_are_read_without_an_option(self) -> None:
        import json

        real = Path(__file__).resolve().parents[3] / "Andarium"
        for name in ("Background", "WhatsNewBackground"):
            catalog = json.loads(
                (real / "Localization" / f"{name}.xcstrings").read_text(encoding="utf-8")
            )
            word = sorted(catalog["strings"], key=len)[-1]
            app = self.app()
            self.table(
                app,
                "en.lproj/Localizable.strings",
                plistlib.dumps({word: word}, fmt=plistlib.FMT_BINARY),
            )
            with self.subTest(catalog=name, word=word):
                self.altstore_refuses(
                    app, "en.lproj/Localizable.strings: holds words of the background modes"
                )
                self.release_and_debug_pass(app)
        note = json.loads(
            (real / "Andarium" / "Shared" / "WhatsNewBackground.json").read_text(encoding="utf-8")
        )[0]["entries"][0]["id"]
        app = self.app()
        self.table(app, "WhatsNew.json", json.dumps([{"entries": [{"id": note}]}]))
        self.altstore_refuses(app, "WhatsNew.json: holds words of the background modes")

    def test_words_that_cannot_be_read_are_refused_for_altstore_and_only_for_it(self) -> None:
        import json

        app = self.app()
        for broken in (
            "Localization/Background.xcstrings",
            "Localization/WhatsNewBackground.xcstrings",
            "Andarium/Shared/WhatsNewBackground.json",
        ):
            sources = self.sources()
            (sources / broken).unlink()
            with self.subTest(missing=broken):
                self.altstore_refuses(app, f"{broken}: cannot be read", "--sources", str(sources))
                done = run(app, "--sources", str(sources))
                self.assertEqual(done.returncode, 0, done.stderr)
        for relative, content in (
            ("Localization/Background.xcstrings", "not json"),
            ("Localization/Background.xcstrings", json.dumps({"strings": {}})),
            ("Andarium/Shared/WhatsNewBackground.json", "[]"),
            ("Andarium/Shared/WhatsNewBackground.json", json.dumps([{"entries": []}])),
        ):
            sources = self.sources()
            (sources / relative).write_text(content)
            with self.subTest(relative=relative, content=content):
                self.altstore_refuses(app, f"{relative}: ", "--sources", str(sources))
        self.altstore_refuses(app, "cannot be read", "--sources", str(self.root / "nowhere"))

    def test_the_two_always_location_strings_are_words_of_every_table(self) -> None:
        sources = self.sources()
        for key in (
            "NSLocationAlwaysAndWhenInUseUsageDescription",
            "NSLocationAlwaysUsageDescription",
        ):
            app = self.app()
            self.table(app, "en.lproj/InfoPlist.strings", f'"{key}" = "Always.";\n')
            with self.subTest(key=key):
                self.altstore_refuses(
                    app,
                    "en.lproj/InfoPlist.strings: holds words of the background modes",
                    "--sources",
                    str(sources),
                )
                self.release_and_debug_pass(app)
        app = self.app()
        self.table(
            app,
            "en.lproj/InfoPlist.strings",
            '"NSLocationWhenInUseUsageDescription" = "In use.";\n',
        )
        self.altstore_passes(app, "--sources", str(sources))

    def test_the_tables_are_refused_by_name_in_every_form(self) -> None:
        for relative in (
            "Background.xcstrings",
            "WhatsNewBackground.xcstrings",
            "en.lproj/Background.loctable",
            "Resources/WhatsNewBackground.loctable",
            "en.lproj/WhatsNewBackground.stringsdict",
        ):
            app = self.app()
            self.table(app, relative, "{}")
            with self.subTest(relative=relative):
                self.altstore_refuses(app, f"{relative}: a string table or release-note file")
                self.release_and_debug_pass(app)

    def test_every_finding_is_reported_not_only_the_first(self) -> None:
        app = self.app_with(
            self.loading(self.AVKIT, self.MEDIA_PLAYER) + b"\0NowPlayingCenter\0",
            UIBackgroundModes=["audio"],
        )
        (app / "en.lproj").mkdir()
        (app / "en.lproj" / "Background.strings").write_text("{}")
        done = run(app, *self.ALTSTORE)
        self.assertEqual(done.returncode, 1)
        self.assertEqual(len(done.stderr.strip().splitlines()), 5, done.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
