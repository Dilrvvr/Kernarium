#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""tools/rootfs/vulkan/build-runtime.py builds the guest runtime the way the sealer verifies it.

The sealer's own configure options and install steps are issued in order and the
result is staged; the commands are recorded, none is run.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import importlib.util
import io
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[3]


def load_tool(name: str, relative: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / relative)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


runtime_build = load_tool("uml_vulkan_build_runtime", "tools/rootfs/vulkan/build-runtime.py")


class RuntimeBuild(unittest.TestCase):
    """build-runtime.py issues the sealer's own configure options, in order, and then stages."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.sources = self.directory / "sources"
        stage_runtime = runtime_build.load("vulkan_stage_runtime_test", "stage-runtime.py")
        self.sealer = stage_runtime.sealer
        for component in stage_runtime.RUNTIME_COMPONENTS:
            (self.sources / self.sealer.SOURCE_DIRECTORIES[component]).mkdir(parents=True)
        metadata = self.directory / "metadata"
        metadata.mkdir()
        shutil.copy(ROOT / "tools/rootfs/vulkan/sources.tsv", metadata)
        self.archive = self.sources / "wayland-protocols-1.49.tar.xz"
        with tarfile.open(self.archive, "w:xz") as archive:
            check = b"project('wayland-protocols', version: '1.49')\n"
            entry = tarfile.TarInfo("wayland-protocols-1.49/meson.build")
            entry.size = len(check)
            archive.addfile(entry, io.BytesIO(check))
        digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        (metadata / "archives.tsv").write_text(
            f"name\turl\tsha256\n{self.archive.name}\thttps://example.invalid/{self.archive.name}\t{digest}\n"
        )
        self.options = argparse.Namespace(
            architecture="amd64",
            sources=self.sources,
            work_root=self.directory / "work",
            metadata_root=metadata,
            outer_root=ROOT,
            runtime_root=self.directory / "runtime",
            receipt=self.directory / "receipt.json",
            closure_root=self.directory / "closure",
        )
        self.commands: list[list[str]] = []
        self.command_environments: dict[tuple[str, ...], dict[str, str] | None] = {}
        self.prepared: list[str] = []
        self.emit_protocol_metadata = True
        self.emit_wayland_metadata = True

    def record_command(self, arguments, *, env: dict[str, str] | None = None) -> None:
        command = [str(argument) for argument in arguments]
        self.commands.append(command)
        self.command_environments[tuple(command)] = env
        if (
            self.emit_protocol_metadata
            and command[:2] == ["meson", "compile"]
            and Path(command[3]).name == "venus-protocol"
        ):
            metadata = Path(command[3]) / "meson-uninstalled/venus-protocol-uninstalled.pc"
            metadata.parent.mkdir(parents=True, exist_ok=True)
            metadata.write_text("Version: 1.1.3\n")
        if (
            self.emit_wayland_metadata
            and command[:3] == ["meson", "install", "-C"]
            and Path(command[3]).name == "wayland-protocols"
        ):
            setup = next(
                step for step in self.commands if step[:3] == ["meson", "setup", command[3]]
            )
            self.assertTrue((Path(setup[3]) / "meson.build").is_file())
            prefix = next(
                arg.removeprefix("--prefix=") for arg in setup if arg.startswith("--prefix=")
            )
            metadata = Path(prefix) / "share/pkgconfig/wayland-protocols.pc"
            metadata.parent.mkdir(parents=True)
            metadata.write_text("Version: 1.49\n")

    def prepare(self, runner, patch_series, sealer, fetched, work_root, metadata_root, row) -> Path:
        self.prepared.append(row["component"])
        return work_root / "sources" / sealer.SOURCE_DIRECTORIES[row["component"]]

    def build(self) -> None:
        with (
            mock.patch.object(runtime_build, "prepare_source", self.prepare),
            mock.patch.object(runtime_build, "require_identity"),
        ):
            runtime_build.build(self.options, runner=self.record_command)

    def test_the_commands_follow_the_sealers_build_order(self) -> None:
        self.build()
        self.assertEqual(
            sorted(self.prepared), ["mesa", "venus-protocol", "vulkan-headers", "vulkan-loader"]
        )
        steps = [command[:2] for command in self.commands]
        self.assertEqual(
            steps,
            [
                ["cmake", "-S"],
                ["cmake", "--build"],
                ["meson", "setup"],
                ["meson", "compile"],
                ["meson", "setup"],
                ["meson", "install"],
                ["meson", "setup"],
                ["meson", "compile"],
                ["meson", "install"],
                ["cmake", "-S"],
                ["cmake", "--build"],
                ["env", self.commands[-2][1]],
                [sys.executable, "-B"],
            ],
        )

    def test_each_component_is_configured_with_the_profiles_options(self) -> None:
        self.build()
        profile = self.sealer.architecture_profile("amd64")
        work = self.options.work_root.resolve()
        headers, _, protocol, _, wayland, _, mesa, _, install, loader, _, loader_install, _ = (
            self.commands
        )
        self.assertTrue(set(self.sealer.VULKAN_HEADERS_OPTIONS) <= set(headers))
        self.assertIn(f"-DCMAKE_INSTALL_PREFIX={work}/stage/vulkan-headers", headers)
        self.assertIn("--wrap-mode=nofallback", protocol)
        self.assertIn("--wrap-mode=nofallback", wayland)
        self.assertIn(f"--prefix={work}/stage/wayland-protocols", wayland)
        self.assertIn("--datadir=share", wayland)
        self.assertIn("-Dtests=false", wayland)
        self.assertTrue(set(profile["mesa_options"]) <= set(mesa))
        self.assertIn("--wrap-mode=nofallback", mesa)
        self.assertIn(f"-Dvenus-protocol-dir={work}/build/venus-protocol", mesa)
        self.assertIn("--no-rebuild", install)
        self.assertEqual(install[install.index("--tags") + 1], "runtime")
        self.assertEqual(install[install.index("--destdir") + 1], f"{work}/stage/mesa")
        self.assertTrue(set(profile["loader_options"]) <= set(loader))
        self.assertIn(f"-DVULKAN_HEADERS_INSTALL_DIR={work}/stage/vulkan-headers", loader)
        self.assertEqual(loader_install[1], f"DESTDIR={work}/stage/vulkan-loader")

    def test_the_stage_step_carries_every_path_and_the_architecture(self) -> None:
        self.build()
        stage = self.commands[-1]
        self.assertTrue(stage[2].endswith("stage-runtime.py"))
        for flag, value in (
            ("--architecture", "amd64"),
            ("--runtime-root", str(self.options.runtime_root)),
            ("--receipt", str(self.options.receipt)),
            ("--closure-root", str(self.options.closure_root)),
            ("--metadata-root", str(self.options.metadata_root.resolve())),
            ("--outer-root", str(ROOT)),
        ):
            self.assertEqual(stage[stage.index(flag) + 1], value, flag)

    def test_the_debian_layout_is_the_default_and_reaches_the_stage_step(self) -> None:
        self.build()
        mesa = next(c for c in self.commands if c[:3] == ["meson", "setup", str(self.mesa_build())])
        loader = next(
            c for c in self.commands if c[:2] == ["cmake", "-S"] and "-DUPDATE_DEPS=OFF" in c
        )
        self.assertIn("--libdir=lib/x86_64-linux-gnu", mesa)
        self.assertIn("-DCMAKE_INSTALL_LIBDIR=lib/x86_64-linux-gnu", loader)
        stage = self.commands[-1]
        self.assertEqual(stage[stage.index("--layout") + 1], "debian")

    def test_the_arch_layout_builds_into_usr_lib_and_reaches_the_stage_step(self) -> None:
        self.options.layout = "arch"
        self.build()
        mesa = next(c for c in self.commands if c[:3] == ["meson", "setup", str(self.mesa_build())])
        loader = next(
            c for c in self.commands if c[:2] == ["cmake", "-S"] and "-DUPDATE_DEPS=OFF" in c
        )
        self.assertEqual([arg for arg in mesa if arg.startswith("--libdir")], ["--libdir=lib"])
        self.assertIn("-DCMAKE_INSTALL_LIBDIR=lib", loader)
        self.assertFalse([arg for arg in mesa + loader if "x86_64-linux-gnu" in arg])
        stage = self.commands[-1]
        self.assertEqual(stage[stage.index("--layout") + 1], "arch")
        self.assertEqual(stage[stage.index("--architecture") + 1], "amd64")

    def test_i386_is_a_cross_build_of_mesa_alone(self) -> None:
        self.options.architecture = "i386"
        self.options.layout = "arch"
        self.build()
        self.assertEqual(sorted(self.prepared), ["mesa", "venus-protocol", "vulkan-headers"])
        profile = self.sealer.architecture_profile("i386", "arch")
        work = self.options.work_root.resolve()
        mesa = next(c for c in self.commands if c[:3] == ["meson", "setup", str(self.mesa_build())])
        cross = work / self.sealer.MESON_CROSS_FILE_NAME
        self.assertIn(f"--cross-file={cross}", mesa)
        self.assertEqual(cross.read_text(encoding="utf-8"), profile["cross_file"])
        self.assertIn("--libdir=lib32", mesa)
        self.assertIn("-Dspirv-tools=disabled", mesa)
        self.assertEqual(mesa.count(f"--cross-file={cross}"), 1)
        self.assertFalse([c for c in self.commands if "-DUPDATE_DEPS=OFF" in c or c[0] == "env"])
        # The protocol and Wayland builds are native: they make headers and XML, not i386 code.
        for command in self.commands:
            if command is not mesa:
                self.assertFalse(
                    [arg for arg in command if arg.startswith("--cross-file")], command
                )
        stage = self.commands[-1]
        self.assertEqual(stage[stage.index("--architecture") + 1], "i386")
        self.assertEqual(stage[stage.index("--layout") + 1], "arch")

    def test_an_amd64_build_names_no_cross_file(self) -> None:
        self.options.layout = "arch"
        self.build()
        self.assertFalse(
            [arg for command in self.commands for arg in command if arg.startswith("--cross-file")]
        )
        self.assertFalse((self.options.work_root / self.sealer.MESON_CROSS_FILE_NAME).exists())

    def test_i386_is_built_only_beside_amd64_in_an_arch_root(self) -> None:
        self.options.architecture = "i386"
        with self.assertRaisesRegex(RuntimeError, "beside amd64 in an Arch root"):
            self.build()
        self.assertFalse(self.options.work_root.exists())
        self.assertEqual(self.commands, [])

    def test_i386_is_chosen_on_the_command_line(self) -> None:
        required = [
            "--sources",
            "/s",
            "--work-root",
            "/w",
            "--runtime-root",
            "/r",
            "--receipt",
            "/c",
            "--closure-root",
            "/z",
        ]
        self.assertEqual(
            runtime_build.parse_arguments([*required, "--architecture", "i386"]).architecture,
            "i386",
        )

    def test_the_graphics_build_script_builds_both_word_sizes_from_one_source_of_patches(
        self,
    ) -> None:
        script = (ROOT / "tools/rootfs/steam-x86_64/build-graphics.sh").read_text()
        body = script.split("build_runtime()", 1)[1].split("\n}\n", 1)[0]
        # One function, so one metadata root: the sources, series and verifiers cannot differ between them.
        self.assertIn("--metadata-root /opt/uml/tools/rootfs/vulkan", body)
        self.assertIn("--sources /graphics/in", body)
        self.assertEqual(
            [line for line in script.splitlines() if line.startswith("build_runtime ")],
            ["build_runtime amd64 ''", "build_runtime i386 -i386"],
        )
        self.assertNotIn("sources.tsv", body)
        # Each runtime is published with its own receipt, which is measured, bound and verified like the other.
        for suffix in ("", "-i386"):
            receipt = f'"$stage/runtime{suffix}.receipt.json"'
            self.assertIn(f'"$builder/graphics/runtime{suffix}" "$stage/runtime{suffix}"', script)
            steps = [
                script.index(f"{step} {receipt}")
                for step in ("--measure-graphics", "--bind", "--verify-graphics")
            ]
            self.assertEqual(steps, sorted(steps), suffix)
            self.assertLess(steps[-1], script.index('producer_publish "$stage" "$output"'))
        self.assertIn('"$builder/graphics/work-i386/sources"', script)

    def test_a_layout_is_chosen_on_the_command_line(self) -> None:
        required = [
            "--sources",
            "/s",
            "--work-root",
            "/w",
            "--runtime-root",
            "/r",
            "--receipt",
            "/c",
            "--closure-root",
            "/z",
        ]
        self.assertEqual(runtime_build.parse_arguments(required).layout, "debian")
        self.assertEqual(
            runtime_build.parse_arguments([*required, "--layout", "arch"]).layout, "arch"
        )
        with mock.patch("sys.stderr", new_callable=io.StringIO), self.assertRaises(SystemExit):
            runtime_build.parse_arguments([*required, "--layout", "ubuntu"])

    def mesa_build(self) -> Path:
        return self.options.work_root.resolve() / "build/mesa"

    def test_mesa_finds_both_pinned_pkgconfig_dependencies_for_each_architecture(self) -> None:
        # Mesa 26.3.1 requires venus-protocol == 1.1.3 and wayland-protocols >= 1.49.
        sources = {
            row["component"]: row
            for row in self.sealer.read_tsv(self.options.metadata_root / "sources.tsv")
        }
        self.assertEqual(sources["mesa"]["release_ref"], "mesa-26.3.1")
        self.assertEqual(sources["venus-protocol"]["release_ref"], "v1.1.3")
        for architecture in ("amd64", "arm64"):
            with self.subTest(architecture=architecture):
                self.options.architecture = architecture
                self.options.work_root = work = (self.directory / architecture).resolve()
                self.commands.clear()
                self.build()
                protocol = work / "build/venus-protocol"
                mesa = next(
                    command
                    for command in self.commands
                    if command[:3] == ["meson", "setup", str(work / "build/mesa")]
                )
                (search,) = [
                    arg.split("=", 1)[1] for arg in mesa if arg.startswith("--pkg-config-path=")
                ]
                directories = [Path(directory) for directory in search.split(",")]
                self.assertEqual(
                    directories,
                    [
                        protocol / "meson-uninstalled",
                        work / "stage/wayland-protocols/share/pkgconfig",
                    ],
                )
                self.assertEqual(
                    (directories[0] / "venus-protocol-uninstalled.pc").read_text().strip(),
                    "Version: 1.1.3",
                )
                self.assertEqual(
                    (directories[1] / "wayland-protocols.pc").read_text().strip(), "Version: 1.49"
                )
                self.assertIn(f"-Dvenus-protocol-dir={protocol}", mesa)

    def test_only_wayland_protocol_setup_hides_the_optional_scanner(self) -> None:
        pkgconfig = self.directory / "debian-pkgconfig"
        pkgconfig.mkdir()
        (pkgconfig / "wayland-scanner.pc").write_text("Version: 1.23.1\n")
        inherited = {"PKG_CONFIG_PATH": str(pkgconfig), "PKG_CONFIG_LIBDIR": str(pkgconfig)}
        with mock.patch.dict(runtime_build.os.environ, inherited):
            self.build()
            self.assertEqual(
                {name: runtime_build.os.environ[name] for name in inherited}, inherited
            )
        work = self.options.work_root.resolve()
        (setup,) = [
            tuple(command)
            for command in self.commands
            if command[:3] == ["meson", "setup", str(work / "build/wayland-protocols")]
        ]
        env = self.command_environments[setup]
        self.assertIsNotNone(env)
        self.assertEqual(env["PKG_CONFIG_PATH"], "")
        isolated = Path(env["PKG_CONFIG_LIBDIR"])
        self.assertTrue(isolated.is_relative_to(work))
        self.assertEqual(list(isolated.iterdir()), [])
        self.assertEqual(
            [command for command, env in self.command_environments.items() if env is not None],
            [setup],
        )

    def test_a_changed_wayland_archive_stops_before_building_anything(self) -> None:
        self.archive.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "missing or corrupt build-only archive"):
            self.build()
        self.assertFalse(self.options.work_root.exists())
        self.assertEqual(self.commands, [])

    def test_missing_installed_wayland_metadata_stops_before_mesa_setup(self) -> None:
        self.emit_wayland_metadata = False
        with self.assertRaisesRegex(RuntimeError, "did not install its pkg-config file"):
            self.build()
        self.assertEqual(self.commands[-1][:3], ["meson", "install", "-C"])
        self.assertEqual(Path(self.commands[-1][3]).name, "wayland-protocols")

    def test_missing_pinned_pkgconfig_metadata_stops_before_mesa_setup(self) -> None:
        self.emit_protocol_metadata = False
        with self.assertRaisesRegex(RuntimeError, "did not generate its pkg-config file"):
            self.build()
        self.assertEqual(self.commands[-1][:2], ["meson", "compile"])
        self.assertEqual(Path(self.commands[-1][3]).name, "venus-protocol")

    def test_the_replay_makes_up_no_git_identity(self) -> None:
        self.assertFalse(
            [
                name
                for name in runtime_build.REPLAY_ENVIRONMENT
                if name.startswith(("GIT_AUTHOR", "GIT_COMMITTER"))
            ]
        )

        def identity() -> dict[str, str]:
            return {
                name: value
                for name, value in runtime_build.os.environ.items()
                if name.startswith(("GIT_AUTHOR", "GIT_COMMITTER"))
            }

        before = identity()
        self.build()
        self.assertEqual(
            identity(), before, "the build adds no author or committer to its environment"
        )

    def test_the_replay_commits_carry_the_callers_identity_or_the_build_stops(self) -> None:
        patch_series = runtime_build.load(
            "vulkan_stage_runtime_identity", "stage-runtime.py"
        ).sealer.patch_series
        good = {
            "GIT_AUTHOR_NAME": "A Person",
            "GIT_AUTHOR_EMAIL": "a@mail.test.example.org",
            "GIT_COMMITTER_NAME": "A Person",
            "GIT_COMMITTER_EMAIL": "a@mail.test.example.org",
        }
        good["GIT_AUTHOR_EMAIL"] = good["GIT_COMMITTER_EMAIL"] = "person@users.noreply.github.com"
        with mock.patch.object(patch_series, "isolated_environment", return_value=good):
            runtime_build.require_identity(patch_series)
        for name, change, role in (
            ("no author name", {"GIT_AUTHOR_NAME": ""}, "author"),
            ("no committer name", {"GIT_COMMITTER_NAME": ""}, "committer"),
            ("a host-derived author email", {"GIT_AUTHOR_EMAIL": "user@host.(none)"}, "author"),
            ("a local committer email", {"GIT_COMMITTER_EMAIL": "build@localhost"}, "committer"),
            ("no email", {"GIT_AUTHOR_EMAIL": ""}, "author"),
        ):
            with (
                self.subTest(name),
                mock.patch.object(
                    patch_series, "isolated_environment", return_value={**good, **change}
                ),
                self.assertRaisesRegex(RuntimeError, f"no {role} identity"),
            ):
                runtime_build.require_identity(patch_series)
        with (
            mock.patch.object(patch_series, "isolated_environment", return_value={}),
            self.assertRaisesRegex(RuntimeError, "no author identity"),
        ):
            runtime_build.require_identity(patch_series)

    def test_the_build_checks_the_identity_before_it_makes_anything(self) -> None:
        with (
            mock.patch.object(
                runtime_build, "require_identity", side_effect=RuntimeError("no identity")
            ),
            self.assertRaisesRegex(RuntimeError, "no identity"),
        ):
            runtime_build.build(self.options, runner=self.record_command)
        self.assertFalse(self.options.work_root.exists())
        self.assertEqual(self.commands, [])

    def test_the_graphics_build_script_hands_the_hosts_identity_to_the_builder_root(self) -> None:
        script = (ROOT / "tools/rootfs/steam-x86_64/build-graphics.sh").read_text()
        self.assertIn('git var "GIT_${role}_IDENT"', script)
        self.assertIn(
            'env "${identity[@]}" python3 -B /opt/uml/tools/rootfs/vulkan/build-runtime.py', script
        )

    def test_an_existing_work_root_is_refused(self) -> None:
        self.options.work_root.mkdir()
        with self.assertRaises(Exception):
            self.build()
        self.assertEqual(self.commands, [])

    def test_a_component_is_cloned_pinned_and_replayed(self) -> None:
        sealer = self.sealer
        rows = {
            row["component"]: row
            for row in sealer.read_tsv(ROOT / "tools/rootfs/vulkan/sources.tsv")
        }
        patch_series = mock.Mock()
        work = self.directory / "w"
        with mock.patch.object(sealer, "expected_tree", return_value="t" * 40):
            destination = runtime_build.prepare_source(
                self.record_command,
                patch_series,
                sealer,
                self.sources / "mesa",
                work,
                ROOT / "tools/rootfs/vulkan",
                rows["mesa"],
            )
        self.assertEqual(destination, work / "sources/mesa")
        self.assertEqual(self.commands[0][:4], ["git", "clone", "--quiet", "--no-checkout"])
        self.assertEqual(self.commands[1][-2:], ["--detach", rows["mesa"]["base_commit"]])
        patch_series.apply_series.assert_called_once()
        self.assertEqual(patch_series.apply_series.call_args.kwargs["expected_tree"], "t" * 40)

    def test_an_unpatched_component_is_not_replayed(self) -> None:
        sealer = self.sealer
        rows = {
            row["component"]: row
            for row in sealer.read_tsv(ROOT / "tools/rootfs/vulkan/sources.tsv")
        }
        patch_series = mock.Mock()
        runtime_build.prepare_source(
            self.record_command,
            patch_series,
            sealer,
            self.sources / "Vulkan-Loader",
            self.directory / "w",
            ROOT / "tools/rootfs/vulkan",
            rows["vulkan-loader"],
        )
        patch_series.apply_series.assert_not_called()

    def test_the_command_line_needs_root(self) -> None:
        with (
            mock.patch.object(runtime_build.os, "geteuid", return_value=1000),
            mock.patch("sys.stderr", new_callable=io.StringIO) as stderr,
        ):
            status = runtime_build.main(
                [
                    "--sources",
                    "/s",
                    "--work-root",
                    "/w",
                    "--runtime-root",
                    "/r",
                    "--receipt",
                    "/c",
                    "--closure-root",
                    "/z",
                ]
            )
        self.assertEqual(status, 1)
        self.assertIn("run as root", stderr.getvalue())

    def test_a_failure_is_one_message_and_a_status(self) -> None:
        with (
            mock.patch.object(runtime_build.os, "geteuid", return_value=0),
            mock.patch.object(runtime_build, "build", side_effect=RuntimeError("boom")),
            mock.patch("sys.stderr", new_callable=io.StringIO) as stderr,
        ):
            status = runtime_build.main(
                [
                    "--sources",
                    "/s",
                    "--work-root",
                    "/w",
                    "--runtime-root",
                    "/r",
                    "--receipt",
                    "/c",
                    "--closure-root",
                    "/z",
                ]
            )
        self.assertEqual(status, 1)
        self.assertIn("RuntimeError: boom", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
