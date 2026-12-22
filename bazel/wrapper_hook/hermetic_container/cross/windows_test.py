"""Unit tests for bazel.wrapper_hook.hermetic_container.cross.windows."""

from __future__ import annotations

import importlib.util
import json
import os
import pathlib
import platform
import shutil
import tempfile
import unittest
from collections.abc import Mapping, Sequence
from contextlib import ExitStack, redirect_stdout
from io import StringIO
from unittest import mock

from bazel.wrapper_hook.hermetic_container import (
    bazelrc,
    constants,
    container_actions,
    podman_common,
    runner,
)
from bazel.wrapper_hook.hermetic_container import config as config_module
from bazel.wrapper_hook.hermetic_container import distro as distro_module
from bazel.wrapper_hook.hermetic_container.cross import linux as cross_linux
from bazel.wrapper_hook.hermetic_container.cross import windows as cross_windows

HERMETIC_CONTAINER_PATH = (
    pathlib.Path(__file__).parents[3] / "hermetic_container" / "hermetic_container.py"
)
HERMETIC_CONTAINER_SPEC = importlib.util.spec_from_file_location(
    "hermetic_container_under_test", HERMETIC_CONTAINER_PATH
)
assert HERMETIC_CONTAINER_SPEC is not None
hermetic_container = importlib.util.module_from_spec(HERMETIC_CONTAINER_SPEC)
assert HERMETIC_CONTAINER_SPEC.loader is not None
HERMETIC_CONTAINER_SPEC.loader.exec_module(hermetic_container)


class CrossPlanningTestCase(unittest.TestCase):
    def setUp(self) -> None:
        super().setUp()
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        repo_root = pathlib.Path(directory.name)
        original_paths = bazelrc._bazelrc_paths

        def isolated_paths(
            args: Sequence[str], env: Mapping[str, str], requested_root: pathlib.Path
        ) -> list[pathlib.Path]:
            # Keep explicit test RCs, but exclude the checkout's generated CI RCs
            # and the host's system/home RCs from unit-test planning.
            if requested_root == constants.REPO_ROOT:
                requested_root = repo_root
            return original_paths(["--nosystem_rc", "--nohome_rc", *args], env, requested_root)

        patcher = mock.patch.object(bazelrc, "_bazelrc_paths", side_effect=isolated_paths)
        patcher.start()
        self.addCleanup(patcher.stop)


class WindowsUnittestPolicyTest(unittest.TestCase):
    def test_cross_build_job_limits(self):
        source = constants.REPO_ROOT / ".bazelrc"
        containers = {"ubuntu24": {"container-url": "docker://example.com/image@sha256:abc"}}
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / ".bazelrc").write_text(source.read_text(encoding="utf-8"), encoding="utf-8")
            evergreen_rc = root / ".bazelrc.evergreen"
            for rc, flags, expected in [
                ("", [], "--jobs=300"),
                ("common --jobs=1600\n", [], "--jobs=1600"),
                ("common --jobs=1600\n", ["--jobs=600"], "--jobs=600"),
                ("common --jobs=1600\n", ["--config=public-release-local"], "--jobs=auto"),
            ]:
                with self.subTest(rc=rc, flags=flags):
                    evergreen_rc.write_text(rc, encoding="utf-8")
                    args = cross_windows._bazel_args_with_default_windows_cross_config(
                        ["--nosystem_rc", "--nohome_rc", "build", "//target", *flags],
                        {},
                        "Windows",
                        root,
                    )
                    with mock.patch.object(cross_windows, "REPO_ROOT", root):
                        args = cross_windows._windows_cross_host_wrapper_action_args(
                            args, {}, containers
                        )
                    options = bazelrc._bazel_effective_options(
                        args, {}, root, platform_specific_config="windows"
                    )
                    jobs = [option for option in options if option.startswith("--jobs=")]
                    self.assertEqual(jobs[-1], expected)

    def test_repository_local_and_native_policies_are_independent(self):
        source = constants.REPO_ROOT / ".bazelrc"
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / ".bazelrc").write_text(source.read_text(encoding="utf-8"), encoding="utf-8")
            for config in ["local", "no-remote-exec", "public-release-local", "windows-native"]:
                with self.subTest(config=config):
                    args = [
                        "--nosystem_rc",
                        "--nohome_rc",
                        "build",
                        f"--config={config}",
                        "//target",
                    ]
                    expected = (
                        config_module.IntegrationMode.DIRECT
                        if config == "windows-native"
                        else config_module.IntegrationMode.WINDOWS_CROSS_HOST
                    )
                    self.assertEqual(
                        runner.select_integration_mode(
                            args=args, env={}, system="Windows", repo_root=root
                        ),
                        expected,
                    )
                    self.assertTrue(
                        cross_windows._windows_cross_remote_execution_disabled(args, {}, root)
                    )
                    options = cross_windows._windows_cross_user_options(args, {}, root)
                    if config == "local":
                        for flag in [
                            "--remote_cache=",
                            "--experimental_remote_downloader=",
                            "--tls_client_certificate=",
                            "--tls_client_key=",
                            "--bes_backend=",
                        ]:
                            self.assertIn(flag, options)
                    else:
                        self.assertNotIn("--remote_cache=", options)

    def test_native_rollback_has_no_remote_only_link_strategies(self):
        source = constants.REPO_ROOT / ".bazelrc"
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / ".bazelrc").write_text(source.read_text(encoding="utf-8"), encoding="utf-8")
            args = ["--nosystem_rc", "--nohome_rc", "test", "--config=windows_unittest", "//target"]
            for switch in [
                "MONGO_WINDOWS_CROSS_DEFAULT_CONFIG",
                "MONGO_BAZEL_USE_HERMETIC_CONTAINER",
            ]:
                with self.subTest(switch=switch):
                    env = {switch: "0"}
                    self.assertFalse(
                        runner.should_use_hermetic_container(
                            args=args, env=env, system="Windows", repo_root=root
                        )
                    )
                    options = bazelrc._bazel_effective_options(args, env, root)
                    self.assertIn("--linkstatic=True", options)
                    self.assertIn("--run_under=//bazel:windows_test_launcher", options)
                    self.assertNotIn("--//bazel/config:remote_link=True", options)
                    for mnemonic in [
                        "CppLink",
                        "CppArchive",
                        "SolibSymlink",
                        "ExtractDebugInfo",
                        "StripDebugInfo",
                    ]:
                        self.assertNotIn(f"--strategy={mnemonic}=remote", options)


class WindowsCrossExecutionTest(CrossPlanningTestCase):
    def test_automatic_windows_config_activation_follows_option_precedence(self):
        with tempfile.TemporaryDirectory() as directory:
            repo_root = pathlib.Path(directory)
            (repo_root / ".bazelrc").write_text(
                "common --enable_platform_specific_config=false\n"
                "common:enable-host-config --enable_platform_specific_config\n"
                "build:windows --platforms=@local_config_platform//:host\n",
                encoding="utf-8",
            )
            for flags, expected in [
                ([], config_module.IntegrationMode.WINDOWS_CROSS_HOST),
                (["--enable_platform_specific_config=true"], config_module.IntegrationMode.DIRECT),
                (["--config=enable-host-config"], config_module.IntegrationMode.DIRECT),
                (
                    ["--noenable_platform_specific_config", "--enable_platform_specific_config"],
                    config_module.IntegrationMode.DIRECT,
                ),
                (
                    ["--enable_platform_specific_config", "--noenable_platform_specific_config"],
                    config_module.IntegrationMode.WINDOWS_CROSS_HOST,
                ),
            ]:
                with self.subTest(flags=flags):
                    self.assertEqual(
                        runner.select_integration_mode(
                            args=["build", *flags, "//target"],
                            env={},
                            system="Windows",
                            repo_root=repo_root,
                        ),
                        expected,
                    )

    def test_automatic_windows_platform_choices_disable_cross_defaults(self):
        with tempfile.TemporaryDirectory() as directory:
            repo_root = pathlib.Path(directory)
            (repo_root / ".bazelrc").write_text(
                "build --platforms=@internal_platforms_do_not_use//host\n"
                "common --enable_platform_specific_config=true\n"
                "common:windows --remote_executor=\n"
                "common:without-host-config --noenable_platform_specific_config\n"
                "try-import %workspace%/.bazelrc.local\n",
                encoding="utf-8",
            )
            local_rc = repo_root / ".bazelrc.local"
            local_rc.write_text(
                "build:windows --platforms=@local_config_platform//:host\n", encoding="utf-8"
            )
            for command in ["build", "test", "fetch", "cquery", "aquery", "run"]:
                args = [command, "+stdx_test"]
                with self.subTest(command=command):
                    self.assertEqual(
                        runner.select_integration_mode(
                            args=args, env={}, system="Windows", repo_root=repo_root
                        ),
                        config_module.IntegrationMode.DIRECT,
                    )
                    for flags in [
                        ["--noenable_platform_specific_config"],
                        ["--enable_platform_specific_config=false"],
                        ["--config=without-host-config"],
                    ]:
                        with self.subTest(flags=flags):
                            self.assertEqual(
                                runner.select_integration_mode(
                                    args=[command, *flags, "+stdx_test"],
                                    env={},
                                    system="Windows",
                                    repo_root=repo_root,
                                ),
                                config_module.IntegrationMode.WINDOWS_CROSS_HOST,
                            )
            # The repository's automatic Windows remote-executor clearing must
            # not suppress the cross default when no user platform is selected.
            local_rc.write_text("", encoding="utf-8")
            self.assertEqual(
                runner.select_integration_mode(
                    args=["build", "//target"], env={}, system="Windows", repo_root=repo_root
                ),
                config_module.IntegrationMode.WINDOWS_CROSS_HOST,
            )
            for rc_contents in [
                "common:windows --remote_executor=\n",
                "common:windows --config=offline\ncommon:offline --config=no-remote-exec\n",
            ]:
                local_rc.write_text(rc_contents, encoding="utf-8")
                with self.subTest(rc_contents=rc_contents):
                    self.assertEqual(
                        runner.select_integration_mode(
                            args=["build", "//target"],
                            env={},
                            system="Windows",
                            repo_root=repo_root,
                        ),
                        config_module.IntegrationMode.WINDOWS_CROSS_HOST,
                    )

    def test_rc_platform_choices_disable_cross_defaults(self):
        with tempfile.TemporaryDirectory() as directory:
            repo_root = pathlib.Path(directory)
            (repo_root / ".bazelrc").write_text(
                "build --platforms=@internal_platforms_do_not_use//host\n"
                "try-import %workspace%/.bazelrc.local\n"
                "common:native-win --platforms=@local_config_platform//:host\n"
                "common:native-alias --config=native-win\n"
                "common:baseline-alias --platforms=@internal_platforms_do_not_use//host\n",
                encoding="utf-8",
            )
            for command in ["build", "test", "fetch", "cquery", "aquery"]:
                for flags in [
                    ["--config=native-win"],
                    ["--config", "native-alias"],
                    ["--config=baseline-alias"],
                ]:
                    with self.subTest(command=command, flags=flags):
                        self.assertFalse(
                            cross_windows._should_default_windows_cross_config(
                                [command, *flags, "//target"], {}, "Windows", repo_root=repo_root
                            )
                        )
                self.assertEqual(
                    runner.select_integration_mode(
                        args=[command, "//target"], env={}, system="Windows", repo_root=repo_root
                    ),
                    config_module.IntegrationMode.WINDOWS_CROSS_HOST,
                )
            (repo_root / ".bazelrc.local").write_text(
                "build --platforms=@internal_platforms_do_not_use//host\n", encoding="utf-8"
            )
            for command in ["build", "test", "fetch", "cquery", "aquery"]:
                with self.subTest(command=command):
                    self.assertEqual(
                        runner.select_integration_mode(
                            args=[command, "//target"],
                            env={},
                            system="Windows",
                            repo_root=repo_root,
                        ),
                        config_module.IntegrationMode.DIRECT,
                    )

    def test_inherited_rc_scopes_preserve_command_specific_overrides(self):
        with tempfile.TemporaryDirectory() as directory:
            repo_root = pathlib.Path(directory)
            (repo_root / ".bazelrc").write_text(
                "test --remote_executor=\n"
                "test:native --remote_executor=\n"
                "build --remote_executor=grpc://example.invalid\n"
                "build:native --remote_executor=grpc://example.invalid\n",
                encoding="utf-8",
            )
            for flags in [[], ["--config=native"]]:
                with self.subTest(flags=flags):
                    self.assertTrue(
                        bazelrc._remote_execution_disabled_by_args(
                            ["test", *flags, "//target"], env={}, repo_root=repo_root
                        )
                    )
                    self.assertFalse(
                        bazelrc._remote_execution_disabled_by_args(
                            ["build", *flags, "//target"], env={}, repo_root=repo_root
                        )
                    )

    def test_windows_cross_defaults_preserve_explicit_choices(self):
        for command in ["build", "fetch", "cquery", "aquery", "test"]:
            with self.subTest(command=command):
                args = [command, "//src/mongo/stdx:stdx_test"]
                self.assertIn(
                    "--config=windows-cross-x86_64",
                    cross_windows._bazel_args_with_default_windows_cross_config(
                        args, {}, "Windows"
                    ),
                )
                for system in ["Linux", "Darwin"]:
                    self.assertEqual(
                        args,
                        cross_windows._bazel_args_with_default_windows_cross_config(
                            args, {}, system
                        ),
                    )
                for value in ["0", "false", "no", "off"]:
                    self.assertEqual(
                        args,
                        cross_windows._bazel_args_with_default_windows_cross_config(
                            args, {"MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": value}, "Windows"
                        ),
                    )
        for args in [
            ["info"],
            ["run", "format"],
            ["run", "//src/mongo/db:mongod"],
            ["build", "--platforms", "//bazel/platforms:windows_amd64", "//target"],
            ["test", "--config=windows-cross-x86_64", "//target"],
            ["test", "--config=windows-cross-x86_64", "--config=local", "//target"],
        ]:
            with self.subTest(args=args):
                self.assertEqual(
                    args,
                    cross_windows._bazel_args_with_default_windows_cross_config(
                        args, {}, "Windows"
                    ),
                )

    def test_default_windows_cross_image_supports_pinned_llvm_runtime(self):
        from bazel.wrapper_hook.hermetic_container.cross import windows

        containers = distro_module.load_remote_execution_containers()
        image = containers["ubuntu24"]["container-url"]
        args = windows._windows_cross_host_wrapper_action_args(
            ["build", "//target"], {}, containers
        )

        self.assertIn(f"--remote_default_exec_properties=container-image={image}", args)
        self.assertIn(
            f"--action_env=MONGO_WINDOWS_CROSS_ACTION_IMAGE={windows.parse_docker_image(image).full_name}",
            args,
        )

    def test_windows_cross_command_line_overrides_exported_execution_settings(self):
        from bazel.wrapper_hook.hermetic_container.cross import windows

        containers = {
            "ubuntu18": {"container-url": "docker://example.com/old@sha256:123"},
            "ubuntu24": {"container-url": "docker://example.com/image@sha256:abc"},
        }
        command = [
            "build",
            "//target",
            "--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=amd64",
            "--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=custom-x64-pool",
        ]
        for env in (
            {"MONGO_WINDOWS_CROSS_EXEC_ARCH": "arm64"},
            {"MONGO_WINDOWS_CROSS_RBE_POOL": "default"},
            {"MONGO_WINDOWS_CROSS_EXEC_ARCH": "arm64", "MONGO_WINDOWS_CROSS_RBE_POOL": "default"},
        ):
            with self.subTest(env=env):
                args = windows._windows_cross_host_wrapper_action_args(command, env, containers)
                self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=x86_64", args)
                self.assertIn("--remote_default_exec_properties=Pool=custom-x64-pool", args)
                self.assertTrue(
                    any(
                        arg.startswith("--action_env=MONGO_WINDOWS_CROSS_ACTION_CONTAINER_PREFIX=")
                        and "_x86_64_" in arg
                        for arg in args
                    )
                )

    def test_windows_cross_command_line_image_override_applies_to_local_and_remote_actions(self):
        from bazel.wrapper_hook.hermetic_container.cross import windows

        containers = {
            "ubuntu18": {"container-url": "docker://example.com/old@sha256:123"},
            "ubuntu24": {"container-url": "docker://example.com/default@sha256:abc"},
        }
        image = "docker://example.com/override@sha256:def"
        args = windows._windows_cross_host_wrapper_action_args(
            ["build", "//target", f"--repo_env=MONGO_WINDOWS_CROSS_RBE_CONTAINER_IMAGE={image}"],
            {"MONGO_WINDOWS_CROSS_RBE_CONTAINER_IMAGE": "docker://example.com/exported@sha256:123"},
            containers,
        )

        self.assertIn(f"--remote_default_exec_properties=container-image={image}", args)
        self.assertIn(
            "--action_env=MONGO_WINDOWS_CROSS_ACTION_IMAGE=example.com/override@sha256:def", args
        )

    def test_windows_host_execution_arch_and_pool_are_consistent(self):
        from bazel.wrapper_hook.hermetic_container.cross import windows

        containers = {"ubuntu24": {"container-url": "docker://example.com/image@sha256:abc"}}
        for env in (
            {},
            {
                "MONGO_WINDOWS_CROSS_EXEC_ARCH": "amd64",
                "MONGO_WINDOWS_CROSS_RBE_POOL": "custom-x64-pool",
            },
        ):
            args = windows._windows_cross_host_wrapper_action_args(
                ["build", "//target"], env, containers
            )
            self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=x86_64", args)
            pool = env.get("MONGO_WINDOWS_CROSS_RBE_POOL", "x86_64")
            self.assertIn(f"--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL={pool}", args)
            self.assertIn(f"--remote_default_exec_properties=Pool={pool}", args)
        for args, env in (
            (["build"], {"MONGO_WINDOWS_CROSS_RBE_POOL": "default"}),
            (["build"], {"MONGO_WINDOWS_CROSS_EXEC_ARCH": "arm64"}),
            (["build", "--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=arm64"], {}),
            (["build", "--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=arm64"], {}),
        ):
            with self.subTest(args=args, env=env), self.assertRaises(RuntimeError):
                windows._windows_cross_host_wrapper_action_args(args, env, containers)

    def test_evergreen_arm_rbe_preserves_native_windows_actions(self):
        windows = cross_windows
        env = {windows.WINDOWS_CROSS_ARM_RBE_ENV: "1"}
        args = windows._windows_cross_host_wrapper_action_args(
            ["build", "//target"], env, distro_module.load_remote_execution_containers()
        )
        self.assertIn("--remote_default_exec_properties=Pool=default", args)
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=aarch64", args)
        self.assertIn("--repo_env=MONGO_WASI_SDK_EXEC_ARCH=aarch64", args)
        self.assertIn("--repo_env=MONGO_BAZEL_TOOLCHAIN_ARCH=aarch64", args)
        self.assertIn("--//bazel/config:macos_cross_linux_python_arch=aarch64", args)
        self.assertIn("--strategy=CppCompile=remote", args)
        self.assertIn("--strategy=CppLink=remote", args)
        self.assertIn("--strategy=PackageZip=local", args)
        self.assertIn("--strategy=WixLight=local", args)
        self.assertIn("--strategy=TestRunner=standalone", args)
        self.assertFalse(windows._windows_container_actions_requested(args))

        local = windows._windows_cross_host_wrapper_action_args(
            ["build", "--config=no-remote-exec", "//target"],
            env,
            distro_module.load_remote_execution_containers(),
        )
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=x86_64", local)
        self.assertTrue(windows._windows_container_actions_requested(local))

    def test_cached_llvm_fallback_matches_selected_execution_arch(self):
        windows = cross_windows
        containers = distro_module.load_remote_execution_containers()
        arm_rbe = {windows.WINDOWS_CROSS_ARM_RBE_ENV: "1"}
        with tempfile.TemporaryDirectory() as directory:
            repo_root = pathlib.Path(directory)
            llvm_path = repo_root / ".tmp" / "hermetic_container" / "windows-cross-llvm-19"
            (llvm_path / "bin").mkdir(parents=True)
            for binary in ("clang", "clang-cl"):
                (llvm_path / "bin" / binary).touch()

            for command, flags, env, arch in (
                (
                    "build",
                    [
                        "--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=arm64",
                        "--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=default",
                    ],
                    {},
                    "aarch64",
                ),
                ("build", [], arm_rbe, "aarch64"),
                ("build", ["--config=no-remote-exec"], arm_rbe, "x86_64"),
                (
                    "build",
                    [
                        "--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=amd64",
                        "--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=x86_64",
                    ],
                    arm_rbe,
                    "x86_64",
                ),
                ("run", ["--", "--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=arm64"], {}, "x86_64"),
            ):
                with self.subTest(command=command, flags=flags, env=env):
                    args = [command, f"--config={windows.WINDOWS_CROSS_CONFIG}", "//target", *flags]
                    prepared = windows._prepare_windows_cross_env(
                        args,
                        {**env, "MONGO_WINDOWS_CROSS_SYSROOT_PATH": str(repo_root)},
                        repo_root,
                        "Windows",
                    )
                    if command == "run":
                        args = windows._windows_cross_host_run_plan(args).build_args
                    args = windows._windows_cross_host_wrapper_action_args(
                        args, prepared, containers
                    )
                    repo_env = bazelrc._repo_env_overrides_from_args(args)
                    self.assertEqual(repo_env["MONGO_WASI_SDK_EXEC_ARCH"], arch)
                    self.assertEqual(
                        repo_env.get("MONGO_WINDOWS_CROSS_LLVM_PATH"),
                        str(llvm_path) if arch == "x86_64" else None,
                    )

    def test_run_hermetic_container_dry_run_plans_windows_cross_host_run(self):
        image = distro_module.parse_docker_image("quay.io/mongodb/rbe@sha256:abc123")
        config = config_module.HermeticContainerConfig(
            distro="amazon_linux_2023",
            docker_image=image,
            instance_name="test",
            bazel_real="C:/bazel.exe",
            bazel_command="/tmp/bazel-linux",
            bazel_user_output_root="C:/tmp/output",
            hermetic_container_run_file="C:/tmp/run",
            user="",
            volumes=[],
            env_vars=[],
            platform="",
            privileged=False,
        )

        stdout = StringIO()
        with (
            mock.patch.object(platform, "system", return_value="Windows"),
            mock.patch.object(
                runner,
                "build_hermetic_container_config",
                return_value=config,
            ),
            redirect_stdout(stdout),
        ):
            rc = runner.run_hermetic_container(
                "C:/bazel.exe",
                ["run", "//src/mongo/stdx:stdx_test", "--", "--fileNameFilter", "stdx"],
                env={
                    "MONGO_HERMETIC_CONTAINER_DRY_RUN": "1",
                    "MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "1",
                    "MONGO_WINDOWS_CROSS_SYSROOT_URL": "https://example.invalid/sysroot.tar.xz",
                    "MONGO_WINDOWS_CROSS_SYSROOT_SHA256": "abc123",
                },
            )

        self.assertEqual(rc, 0)
        dry_run = json.loads(stdout.getvalue().splitlines()[-1])
        self.assertNotIn("hermetic_container_config", dry_run)
        self.assertIn("windows_cross_host_wrapper_run", dry_run)
        self.assertIn("build", dry_run["windows_cross_host_wrapper_run"]["build_args"])
        self.assertIn(
            f"--config={cross_windows.WINDOWS_CROSS_CONFIG}",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertIn(
            "//src/mongo/stdx:stdx_test",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertIn(
            "--//bazel/config:windows_cross_local_container_actions=True",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertIn(
            "--remote_executor=grpcs://sodalite.cluster.engflow.com",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertIn(
            "--strategy=CppCompile=remote",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertIn(
            "--strategy=IdlcGenerator=remote",
            dry_run["windows_cross_host_wrapper_run"]["build_args"],
        )
        self.assertEqual(
            dry_run["windows_cross_host_wrapper_run"]["target"], "//src/mongo/stdx:stdx_test"
        )
        self.assertEqual(
            dry_run["windows_cross_host_wrapper_run"]["run_args"], ["--fileNameFilter", "stdx"]
        )

    def test_plans_windows_cross_host_wrapper_action_args(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            [
                "build",
                "--config=windows-cross-x86_64",
                "install-dist-test",
            ],
            {
                "MONGO_HERMETIC_CONTAINER_GIT_LAYER": "0",
                "MONGO_WINDOWS_CROSS_SYSROOT_PATH": "C:/sysroot",
                "MONGO_WINDOWS_CROSS_LLVM_PATH": "C:/llvm",
                "PATH": "C:/tools;C:/python",
            },
            containers={
                "amazon_linux_2023": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}
            },
        )

        self.assertEqual(args[cross_windows._bazel_command_index(args)], "build")
        self.assertIn("--//bazel/config:windows_cross_local_container_actions=True", args)
        self.assertIn("--//bazel/config:idl_use_linux_python=True", args)
        self.assertIn("--strategy=TemplateRenderer=remote", args)
        self.assertIn("--//bazel/config:disable_warnings_as_errors=True", args)
        self.assertIn("--repo_env=MONGO_BAZEL_DOWNLOAD_CROSS_LINUX_PYTHON=1", args)
        self.assertIn("--repo_env=MONGO_BAZEL_CROSS_LINUX_PYTHON_ARCH=x86_64", args)
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_SYSROOT_PATH=C:/sysroot", args)
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_LLVM_PATH=C:/llvm", args)
        self.assertIn("--//bazel/config:windows_cross_host_path=C:/tools;C:/python", args)
        self.assertIn("--remote_executor=grpcs://sodalite.cluster.engflow.com", args)
        self.assertIn(
            "--remote_default_exec_properties=container-image=docker://quay.io/mongodb/rbe@sha256:abc123",
            args,
        )
        self.assertIn("--remote_default_exec_properties=dockerNetwork=standard", args)
        self.assertIn("--remote_default_exec_properties=Pool=x86_64", args)
        self.assertNotIn("--//bazel/config:remote_link=True", args)
        self.assertIn("--spawn_strategy=remote,local", args)
        self.assertIn("--strategy=CppCompile=remote", args)
        self.assertIn("--strategy=CppLink=persistent-container", args)
        self.assertIn("--strategy=CppArchive=remote", args)
        self.assertIn("--strategy=ConfigHeaderGen=remote", args)
        self.assertIn("--strategy=IdlcGenerator=remote", args)
        self.assertIn("--strategy=WindowsRC=remote", args)
        self.assertIn("--features=-thin_archive", args)
        self.assertIn("--test_strategy=standalone", args)
        self.assertIn("--strategy=TestRunner=standalone", args)
        self.assertIn(
            "--action_env=MONGO_WINDOWS_CROSS_ACTION_IMAGE=quay.io/mongodb/rbe@sha256:abc123",
            args,
        )
        self.assertFalse(
            any(
                argument.startswith("--action_env=")
                and any(
                    variable in argument
                    for variable in (
                        "MONGO_WINDOWS_CROSS_ACTION_DOCKER_COMMAND",
                        "MONGO_WINDOWS_CROSS_ACTION_REPO_ROOT",
                        "MONGO_WINDOWS_CROSS_ACTION_HOME",
                        "MONGO_WINDOWS_CROSS_ACTION_WRAPPER_SCRIPT",
                        "MONGO_WINDOWS_CROSS_ACTION_PYTHON",
                        "MONGO_WINDOWS_CROSS_LLVM_PATH",
                        "MONGO_WINDOWS_CROSS_SYSROOT_PATH",
                        "DOCKER_HOST",
                        "DOCKER_CONTEXT",
                        "DOCKER_CONFIG",
                    )
                )
                for argument in args
            )
        )


@unittest.skipIf(os.name == "nt", "Linux cross planning requires a POSIX host")
class LinuxCrossRbePlanningTest(CrossPlanningTestCase):
    def test_plans_linux_s390x_cross_rbe_host_args(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "test",
                "--config=linux-s390x-cross-rbe",
                "//src/mongo/stdx:stdx_test",
            ],
            {},
            containers={"rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}},
        )

        self.assertEqual(args[0], "test")
        self.assertIn("--config=linux-s390x-cross-rbe", args)
        self.assertIn("--remote_executor=grpcs://sodalite.cluster.engflow.com", args)
        self.assertIn(
            "--remote_default_exec_properties=container-image=docker://quay.io/mongodb/rbe@sha256:abc123",
            args,
        )
        self.assertIn("--remote_default_exec_properties=dockerNetwork=standard", args)
        self.assertIn("--remote_default_exec_properties=Pool=x86_64", args)
        self.assertIn("--extra_execution_platforms=//bazel/platforms:rhel9_amd64_cross", args)
        self.assertIn("--repo_env=MONGO_LINUX_CROSS_TOOLCHAIN=rhel9_s390x_on_rhel9_x86_64", args)
        self.assertIn("--repo_env=MONGO_WASI_SDK_EXEC_ARCH=x86_64", args)
        self.assertIn("--define=MONGO_IBM_CROSS=1", args)
        self.assertIn("--repo_env=MONGO_BAZEL_DOWNLOAD_CROSS_LINUX_PYTHON=1", args)
        self.assertIn("--repo_env=MONGO_BAZEL_CROSS_LINUX_PYTHON_ARCH=x86_64", args)
        self.assertIn("--//bazel/config:idl_use_linux_python=True", args)
        self.assertNotIn("--//bazel/config:remote_link=True", args)
        self.assertIn("--spawn_strategy=remote,local", args)
        self.assertNotIn("--spawn_strategy=local", args)
        self.assertIn("--strategy=CppCompile=remote", args)
        self.assertIn("--remote_upload_local_results=false", args)
        for mnemonic in (
            "CppLink",
            "CppArchive",
            "SolibSymlink",
            "ExtractDebugInfo",
            "StripDebugInfo",
            "CcGenerateIntermediateDwp",
            "CcGenerateDwp",
            "GdbGenerateIndex",
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=local", args)
        self.assertGreater(
            args.index("--remote_upload_local_results=false"),
            args.index("--config=linux-s390x-cross-rbe"),
        )
        self.assertNotIn("--strategy=CppLink=remote", args)
        self.assertNotIn("--strategy=CppArchive=remote", args)
        self.assertIn("--strategy=IdlcGenerator=remote", args)
        self.assertIn("--//bazel/config:remote_link=False", args)
        self.assertIn("--test_strategy=standalone", args)
        self.assertIn("--strategy=TestRunner=standalone", args)
        runtime_env = next(
            argument for argument in args if argument.startswith("--test_env=LD_LIBRARY_PATH=")
        )
        # Both canonical repo spellings are emitted: Bazel 9 uses
        # +<extension>+<repo>, Bazel 7 used _main~<extension>~<repo>.
        self.assertIn(
            "+setup_mongo_linux_cross_toolchains_extension+"
            "mongo_linux_cross_toolchain_v5_rhel9_s390x_on_rhel9_x86_64/target/stow/gcc-v5/lib64",
            runtime_env,
        )
        self.assertIn(
            "_main~setup_mongo_linux_cross_toolchains_extension~"
            "mongo_linux_cross_toolchain_v5_rhel9_s390x_on_rhel9_x86_64/target/stow/gcc-v5/lib64",
            runtime_env,
        )
        self.assertGreater(
            args.index("--strategy=TestRunner=standalone"),
            args.index("--config=linux-s390x-cross-rbe"),
        )

    def test_plans_linux_s390x_cross_rbe_remote_link_host_args(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "build",
                "--config=linux-s390x-cross-rbe",
                "--config=remote_link",
                "install-dist-test",
            ],
            {},
            containers={"rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}},
        )

        self.assertIn("--//bazel/config:remote_link=False", args)
        self.assertIn("--strategy=CppLink=local", args)
        self.assertIn("--strategy=CppArchive=local", args)
        self.assertIn("--strategy=SolibSymlink=local", args)
        self.assertIn("--remote_upload_local_results=false", args)
        self.assertNotIn("--strategy=CppLink=remote", args)

    def test_linux_cross_rbe_local_output_actions_use_host_container(self):
        args = cross_linux._linux_host_container_action_args(
            cross_linux._linux_cross_rbe_host_args(
                [
                    "build",
                    "--config=linux-s390x-cross-rbe",
                    "install-dist-test",
                ],
                {},
                containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:123"}},
            ),
            {},
            remote_compile_only=True,
        )

        for mnemonic in (
            "CppLink",
            "CppArchive",
            "CppArchiveDist",
            "SolibSymlink",
            "ExtractDebugInfo",
            "StripDebugInfo",
            "ObjcopyEmbedData",
            "CcGenerateIntermediateDwp",
            "CcGenerateDwp",
            "GdbGenerateIndex",
            "GdbApplyIndex",
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=persistent-container,local", args)
                self.assertNotIn(f"--strategy={mnemonic}=remote", args)

        for mnemonic in (
            "CppCompile",
            "Rustc",
            "RustcMetadata",
            *(
                mnemonic
                for mnemonic in cross_linux.LINUX_CROSS_REMOTE_COMPILE_MNEMONICS
                if mnemonic not in ("Genrule", "WasmAotCompile")
            ),
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=remote", args)
        # Genrule is remote-first but tolerates no-remote-tagged genrules
        # (e.g. the resmoke TSS test list) via the native container fallback.
        self.assertIn("--strategy=Genrule=remote,persistent-container,local", args)
        # WasmAotCompile is remote-first with a persistent-container fallback:
        # the execution-platform CLI runs locally where the execution platform
        # matches the host architecture (the arm64 s390x-cross compile distros).
        self.assertIn("--strategy=WasmAotCompile=remote,persistent-container,local", args)
        self.assertIn(
            r"--strategy_regexp=.*Linking .*\[for tool\].*=remote",
            args,
        )
        self.assertIn(r"--strategy_regexp=.*Linking .*\.wasm.*=remote", args)

    def test_linux_cross_rbe_runs_wasm_aot_and_remote_generators(self):
        args = cross_linux._linux_host_container_action_args(
            cross_linux._linux_cross_rbe_host_args(
                [
                    "build",
                    "--config=linux-s390x-cross-rbe",
                    "install-dist-test",
                ],
                {},
                containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:123"}},
            ),
            {},
            remote_compile_only=True,
        )

        # The cross compile task uses the execution-platform Wasmtime CLI,
        # remote-first with a persistent-container fallback. Bindgen tools also
        # run on the foreign execution platform without a fallback.
        self.assertIn("--strategy=WasmAotCompile=remote,persistent-container,local", args)
        self.assertNotIn("--strategy=WasmAotCompile=remote", args)
        for mnemonic in ("WitBindgenC", "RustWasmBindgen"):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=remote", args)
                self.assertNotIn(f"--strategy={mnemonic}=persistent-container,local", args)
        # WASI compile and link actions still use the execution-architecture SDK.
        self.assertIn("--strategy=CppCompile=remote", args)
        self.assertIn(r"--strategy_regexp=.*Linking .*\.wasm.*=remote", args)

    def test_linux_cross_rbe_native_host_runs_wasm_aot_remotely(self):
        with mock.patch.object(cross_linux, "normalize_arch", return_value="s390x"):
            args = cross_linux._linux_host_container_action_args(
                cross_linux._linux_cross_rbe_host_args(
                    [
                        "build",
                        "--config=linux-s390x-cross-rbe",
                        "install-dist-test",
                    ],
                    {},
                    containers={
                        "rhel9": {"container-url": "docker://example.invalid/rbe@sha256:123"}
                    },
                ),
                {},
                remote_compile_only=True,
            )

        self.assertIn("--strategy=WasmAotCompile=remote,persistent-container,local", args)

    def test_linux_cross_rbe_local_test_strategy_overrides_remote_test_config(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "test",
                "--config=linux-s390x-cross-rbe",
                "--config=remote_test",
                "//src/mongo/stdx:stdx_test",
            ],
            {},
            containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:123"}},
        )

        self.assertGreater(
            args.index("--strategy=TestRunner=standalone"),
            args.index("--config=remote_test"),
        )

    def test_linux_cross_rbe_coverage_uses_local_test_strategy(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "coverage",
                "--config=linux-ppc64le-cross-rbe",
                "--config=remote_test",
                "//src/mongo/stdx:stdx_test",
            ],
            {},
            containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:123"}},
        )

        self.assertGreater(
            args.index("--strategy=TestRunner=standalone"),
            args.index("--config=remote_test"),
        )

    def test_linux_cross_rbe_remote_mode_is_compile_only(self):
        args = [
            "build",
            "--config=linux-ppc64le-rhel10-cross-rbe",
            "--config=remote_test",
            "install-dist-test",
        ]
        host_args = cross_linux._linux_host_container_action_args(
            cross_linux._linux_cross_rbe_host_args(
                args,
                {},
                containers={"rhel10": {"container-url": "docker://example.invalid/rbe@sha256:123"}},
            ),
            {},
            remote_compile_only=True,
        )

        for mnemonic in (
            "CppCompile",
            "Rustc",
            "RustcMetadata",
            *(
                mnemonic
                for mnemonic in cross_linux.LINUX_CROSS_REMOTE_COMPILE_MNEMONICS
                if mnemonic not in ("Genrule", "WasmAotCompile")
            ),
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=remote", host_args)
        # Genrule is remote-first but must tolerate targets tagged no-remote
        # (the resmoke TSS test list genrule needs host credentials and
        # network) instead of failing strategy selection.
        self.assertIn("--strategy=Genrule=remote,persistent-container,local", host_args)
        # WasmAotCompile is remote-first with a persistent-container fallback.
        self.assertIn("--strategy=WasmAotCompile=remote,persistent-container,local", host_args)
        # Keep the failure-prone execution-platform tools covered explicitly so
        # removing them from the policy tuple cannot silently regress cross builds.
        for mnemonic in (
            "WheelBuild",
            "WheelInstall",
            "UpbAmalgamation",
            "EmbedEditionDefaults",
            "PycrossTargetEnvironment",
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=remote", host_args)
        # The host-side tar metadata writer is explicitly tagged no-remote by
        # rules_pkg and must remain local even though other execution-platform
        # tools (including Genrule, WheelBuild, and WheelInstall) are remote in cross mode.
        self.assertIn("--strategy=PyWriteBuildData=persistent-container,local", host_args)
        self.assertNotIn("--strategy=PyWriteBuildData=remote", host_args)
        # Signing and public-key generation are release/provenance actions. They must
        # use the native IBM persistent container even when compilation is remote.
        for mnemonic in ("EmbedPublicKeyHeader", "GpgExportArmored", "GpgSign"):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=persistent-container,local", host_args)
                self.assertNotIn(f"--strategy={mnemonic}=remote", host_args)
        # These host-only Python generators are constrained to the native host
        # execution platform, so their local persistent-container actions never
        # attempt to execute a foreign Python runtime on IBM hosts.
        for mnemonic in (
            "MongoPrettyPrinterTestCreation",
            "CertificateGenerator",
            "ExtractCertificateGenerationYear",
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=persistent-container,local", host_args)
                self.assertNotIn(f"--strategy={mnemonic}=remote", host_args)
        for mnemonic in ("CppLink", "CppArchive", "TestRunner"):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(
                    f"--strategy={mnemonic}="
                    + ("persistent-container,local" if mnemonic != "TestRunner" else "local"),
                    host_args,
                )
        self.assertIn("--spawn_strategy=local", host_args)
        self.assertTrue(
            any(
                argument.startswith("--modify_execution_info=^(MongoInstallRule|")
                for argument in host_args
            )
        )

    def test_linux_cross_rbe_release_local_mode_uses_native_toolchain(self):
        for config_name, native_platform, foreign_platform in (
            (
                "linux-s390x-rhel8-cross-rbe",
                "//bazel/platforms:rhel8_s390x",
                "//bazel/platforms:rhel8_amd64_cross",
            ),
            (
                "linux-s390x-rhel9-cross-rbe",
                "//bazel/platforms:rhel9_s390x",
                "//bazel/platforms:rhel9_amd64_cross",
            ),
            (
                "linux-ppc64le-rhel10-cross-rbe",
                "//bazel/platforms:rhel10_ppc64le",
                "//bazel/platforms:rhel10_amd64_cross",
            ),
        ):
            with self.subTest(config=config_name):
                args = [
                    "build",
                    f"--config={config_name}",
                    "--config=public-release-local",
                    "install-dist-test",
                    *constants.RELEASE_LOCAL_SAFETY_SUFFIX,
                ]
                config = cross_linux._linux_cross_rbe_config(
                    args, env={}, repo_root=constants.REPO_ROOT
                )
                self.assertIsNotNone(config)
                host_args = cross_linux._linux_host_container_action_args(
                    cross_linux._linux_cross_rbe_local_host_args(args, config),
                    {},
                    force_local=True,
                )

                self.assertIn(f"--platforms={native_platform}", host_args)
                self.assertIn("--extra_execution_platforms=", host_args)
                self.assertIn(f"--extra_execution_platforms={native_platform}", host_args)
                self.assertIn("--extra_toolchains=", host_args)
                self.assertIn("--remote_executor=", host_args)
                self.assertIn("--noremote_accept_cached", host_args)
                self.assertIn("--modify_execution_info=.*=+no-cache", host_args)
                self.assertNotIn("--remote_cache=", host_args)
                self.assertIn("--define=MONGO_IBM_CROSS=0", host_args)
                self.assertIn("--linker=auto", host_args)
                self.assertNotIn(f"--extra_execution_platforms={foreign_platform}", host_args)
                for mnemonic in (
                    "CppCompile",
                    "Rustc",
                    "CppLink",
                    "CppArchive",
                    "Genrule",
                    "WheelInstall",
                    "PyWriteBuildData",
                ):
                    with self.subTest(mnemonic=mnemonic):
                        self.assertIn(
                            f"--strategy={mnemonic}=persistent-container,local", host_args
                        )
                        self.assertNotIn(f"--strategy={mnemonic}=remote", host_args)
                self.assertEqual(
                    tuple(host_args[-len(constants.RELEASE_LOCAL_SAFETY_SUFFIX) :]),
                    constants.RELEASE_LOCAL_SAFETY_SUFFIX,
                )

    def test_linux_cross_local_release_clears_cross_process_environment(self):
        process_env = cross_linux._linux_cross_local_process_env(
            {
                "MONGO_LINUX_CROSS_TOOLCHAIN": "rhel9_s390x_on_rhel9_x86_64",
                "MONGO_WASI_SDK_EXEC_ARCH": "x86_64",
                "MONGO_BAZEL_CROSS_LINUX_PYTHON_ARCH": "x86_64",
                "MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE": "quay.io/example/foreign@sha256:abc",
            }
        )

        for name in cross_linux.LINUX_CROSS_LOCAL_RELEASE_ENV_VARS:
            with self.subTest(name=name):
                self.assertNotIn(name, process_env)

    def test_linux_cross_local_release_does_not_reuse_cross_container_image(self):
        local_env = cross_linux._linux_cross_local_container_env(
            {"MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE": "quay.io/example/foreign@sha256:abc"},
        )

        self.assertNotIn("MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE", local_env)
        self.assertNotIn("MONGO_HERMETIC_CONTAINER_IMAGE", local_env)

    def test_linux_cross_rbe_forwards_task_scoped_podman_repo_env(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            task_root = pathlib.Path(temp_dir) / "mongo-linux-podman-task-task_123"

            def which(command: str) -> str | None:
                return "/usr/bin/podman" if command == "podman" else None

            with (
                mock.patch.object(
                    cross_linux,
                    "_podman_task_root",
                    return_value=task_root,
                ),
                mock.patch.object(
                    shutil,
                    "which",
                    side_effect=which,
                ),
            ):
                args = cross_linux._linux_cross_rbe_host_args(
                    [
                        "build",
                        "--config=linux-ppc64le-rhel9-cross-rbe",
                        "install-dist-test",
                    ],
                    {"MONGO_PODMAN_TASK_ID": "task/123"},
                    containers={
                        "rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}
                    },
                )

            runtime_dir = task_root / (f"{podman_common.PODMAN_RUNTIME_DIR_PREFIX}{os.getuid()}")
            storage_config = (
                task_root
                / f"{podman_common.PODMAN_STORAGE_DIR_PREFIX}{os.getuid()}"
                / "storage.conf"
            )
            self.assertIn(
                f"--repo_env=CONTAINERS_STORAGE_CONF={storage_config}",
                args,
            )
            containers_config = runtime_dir / "containers.conf"
            self.assertIn(f"--repo_env=CONTAINERS_CONF={containers_config}", args)
            self.assertIn(f"--repo_env=XDG_RUNTIME_DIR={runtime_dir}", args)
            self.assertIn(f"--repo_env=TMPDIR={runtime_dir}", args)
            self.assertIn('driver = "overlay"', storage_config.read_text(encoding="utf-8"))

    def test_linux_cross_rbe_required_podman_uses_task_scoped_repo_env(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            task_root = pathlib.Path(temp_dir) / "mongo-linux-podman-task-task_123"

            def which(command: str) -> str | None:
                return {"docker": "/usr/bin/docker", "podman": "/usr/bin/podman"}.get(command)

            with (
                mock.patch.object(
                    cross_linux,
                    "_podman_task_root",
                    return_value=task_root,
                ),
                mock.patch.object(
                    shutil,
                    "which",
                    side_effect=which,
                ),
                mock.patch.object(
                    cross_linux,
                    "_is_podman_docker_shim",
                    side_effect=AssertionError(
                        "Docker must not be inspected when Podman is required"
                    ),
                ) as is_shim,
            ):
                args = cross_linux._linux_cross_rbe_host_args(
                    ["build", "--config=linux-s390x-rhel9-cross-rbe", "install-dist-test"],
                    {
                        "MONGO_PODMAN_REQUIRED": "true",
                        "MONGO_PODMAN_TASK_ID": "task_123",
                    },
                    containers={
                        "rhel9": {"container-url": "docker://example.invalid/rbe@sha256:abc"}
                    },
                )

        self.assertTrue(any(arg.startswith("--repo_env=CONTAINERS_STORAGE_CONF=") for arg in args))
        self.assertTrue(any(arg.startswith("--repo_env=CONTAINERS_CONF=") for arg in args))
        self.assertTrue(any(arg.startswith("--repo_env=XDG_RUNTIME_DIR=") for arg in args))
        is_shim.assert_not_called()

    def test_linux_cross_rbe_podman_task_id_does_not_override_container_opt_out(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "build",
                "--config=linux-ppc64le-rhel9-cross-rbe",
                "install-dist-test",
            ],
            {
                "MONGO_LINUX_CONTAINER_ACTIONS": "0",
                "MONGO_PODMAN_TASK_ID": "task/123",
            },
            containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:abc"}},
        )

        self.assertFalse(any(arg.startswith("--repo_env=CONTAINERS_STORAGE_CONF=") for arg in args))
        self.assertFalse(any(arg.startswith("--repo_env=XDG_RUNTIME_DIR=") for arg in args))

    def test_linux_cross_rbe_preserves_explicit_podman_repo_env(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "build",
                "--config=linux-s390x-rhel9-cross-rbe",
                "install-dist-test",
            ],
            {
                "CONTAINERS_STORAGE_CONF": "/tmp/explicit-podman/storage.conf",
                "XDG_RUNTIME_DIR": "/tmp/explicit-podman/runtime",
            },
            containers={"rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}},
        )

        self.assertIn(
            "--repo_env=CONTAINERS_STORAGE_CONF=/tmp/explicit-podman/storage.conf",
            args,
        )
        self.assertIn("--repo_env=XDG_RUNTIME_DIR=/tmp/explicit-podman/runtime", args)

    def test_linux_cross_rbe_forwards_explicit_podman_auth_file(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            auth_file = pathlib.Path(temp_dir) / "auth.json"
            auth_file.write_text("{}", encoding="utf-8")
            args = cross_linux._linux_cross_rbe_host_args(
                [
                    "build",
                    "--config=linux-s390x-rhel9-cross-rbe",
                    "install-dist-test",
                ],
                {"REGISTRY_AUTH_FILE": str(auth_file)},
                containers={"rhel9": {"container-url": "docker://example.invalid/rbe@sha256:abc"}},
            )

        self.assertIn(f"--repo_env=REGISTRY_AUTH_FILE={auth_file}", args)

    def test_plans_linux_ppc64le_cross_rbe_arm_host_args(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "build",
                "--config=linux-ppc64le-rhel8-cross-rbe-arm64",
                "install-dist-test",
            ],
            {},
            containers={"rhel8": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}},
        )

        self.assertIn("--extra_execution_platforms=//bazel/platforms:rhel8_arm64_cross", args)
        self.assertIn("--remote_default_exec_properties=Pool=default", args)
        self.assertIn("--repo_env=MONGO_BAZEL_CROSS_LINUX_PYTHON_ARCH=aarch64", args)
        self.assertIn("--repo_env=MONGO_WASI_SDK_EXEC_ARCH=aarch64", args)

    def test_plans_linux_s390x_rhel10_cross_rbe_host_args(self):
        args = cross_linux._linux_cross_rbe_host_args(
            [
                "build",
                "--config=linux-s390x-rhel10-cross-rbe",
                "install-dist-test",
            ],
            {},
            containers={"rhel10": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}},
        )

        self.assertIn("--extra_execution_platforms=//bazel/platforms:rhel10_amd64_cross", args)
        self.assertIn("--repo_env=MONGO_LINUX_CROSS_TOOLCHAIN=rhel10_s390x_on_rhel10_x86_64", args)

    def test_linux_cross_rbe_uses_matching_target_rhel_release(self):
        for distro in ("rhel8", "rhel9", "rhel10"):
            with self.subTest(distro=distro):
                config = cross_linux._linux_cross_rbe_config(
                    ["build", f"--config=linux-s390x-{distro}-cross-rbe"],
                    env={},
                    repo_root=constants.REPO_ROOT,
                )

                self.assertIsNotNone(config)
                self.assertEqual(config.target_distro, distro)
                self.assertEqual(config.exec_distro, distro)

    def test_linux_cross_rbe_process_env_uses_execution_platform(self):
        config = cross_linux.LinuxCrossRBEConfig(
            target_arch="s390x",
            target_distro="rhel10",
            exec_arch="x86_64",
            exec_distro="rhel10",
        )

        process_env = cross_linux._linux_cross_rbe_process_env(
            config,
            {
                "MONGO_LINUX_CROSS_TOOLCHAIN": "stale_s390x_on_s390x",
                "MONGO_WASI_SDK_EXEC_ARCH": "s390x",
            },
        )

        self.assertEqual(
            process_env["MONGO_LINUX_CROSS_TOOLCHAIN"],
            "rhel10_s390x_on_rhel10_x86_64",
        )
        self.assertEqual(process_env["MONGO_WASI_SDK_EXEC_ARCH"], "x86_64")

    def test_linux_cross_rbe_process_env_forwards_task_scoped_podman_state(self):
        config = cross_linux.LinuxCrossRBEConfig(
            target_arch="ppc64le",
            target_distro="rhel9",
            exec_arch="x86_64",
            exec_distro="rhel9",
        )

        with tempfile.TemporaryDirectory() as temp_dir:
            task_root = pathlib.Path(temp_dir) / "mongo-linux-podman-task-task_123"
            runtime_dir = task_root / (f"{podman_common.PODMAN_RUNTIME_DIR_PREFIX}{os.getuid()}")

            def which(command: str) -> str | None:
                return "/usr/bin/podman" if command == "podman" else None

            with (
                mock.patch.object(
                    cross_linux,
                    "_podman_task_root",
                    return_value=task_root,
                ),
                mock.patch.object(
                    shutil,
                    "which",
                    side_effect=which,
                ),
                mock.patch.dict(
                    os.environ,
                    {
                        "TMPDIR": str(runtime_dir),
                        "TMP": str(runtime_dir),
                        "TEMP": str(runtime_dir),
                    },
                ),
            ):
                process_env = cross_linux._linux_cross_rbe_process_env(
                    config,
                    {"MONGO_PODMAN_TASK_ID": "task_123"},
                )

        storage_config = (
            task_root / f"{podman_common.PODMAN_STORAGE_DIR_PREFIX}{os.getuid()}" / "storage.conf"
        )
        self.assertEqual(process_env["CONTAINERS_STORAGE_CONF"], str(storage_config))
        self.assertEqual(process_env["CONTAINERS_CONF"], str(runtime_dir / "containers.conf"))
        self.assertEqual(process_env["XDG_RUNTIME_DIR"], str(runtime_dir))
        # Podman's task runtime is forwarded through --repo_env and actual
        # Podman subprocess environments, but must not become Bazel's global
        # temporary directory. Local host actions can outlive Podman recovery,
        # so inheriting this directory would leave linux-sandbox with a stale
        # bind-mount source.
        self.assertNotEqual(process_env.get("TMPDIR"), str(runtime_dir))
        self.assertNotEqual(process_env.get("TMP"), str(runtime_dir))
        self.assertNotEqual(process_env.get("TEMP"), str(runtime_dir))

    def test_run_hermetic_container_uses_linux_cross_rbe_host_bazel(self):
        containers = {"rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}}

        with (
            mock.patch.object(platform, "system", return_value="Linux"),
            mock.patch.object(
                cross_linux,
                "load_remote_execution_containers",
                return_value=containers,
            ),
            mock.patch.object(runner, "_docker_daemon_status") as docker_status,
            mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
        ):
            rc = runner.run_hermetic_container(
                "/usr/bin/bazel",
                [
                    "query",
                    "--config=linux-s390x-cross-rbe",
                    "--config=remote_link",
                    "//src/mongo/stdx:stdx_test",
                ],
                env={},
            )

        self.assertEqual(rc, 0)
        docker_status.assert_not_called()
        run_direct.assert_called_once()
        self.assertEqual(run_direct.call_args.args[0], "/usr/bin/bazel")
        host_args = run_direct.call_args.args[1]
        self.assertIn("--remote_executor=grpcs://sodalite.cluster.engflow.com", host_args)
        self.assertIn("--strategy=CppCompile=remote", host_args)
        self.assertIn("--strategy=CppLink=local", host_args)
        self.assertIn("--extra_execution_platforms=//bazel/platforms:rhel9_amd64_cross", host_args)

    def test_run_hermetic_container_routes_release_cross_build_locally(self):
        containers = {"rhel9": {"container-url": "docker://example.invalid/native@sha256:123"}}
        stdout = StringIO()

        with (
            mock.patch.object(platform, "system", return_value="Linux"),
            mock.patch.object(
                cross_linux,
                "normalize_arch",
                return_value="s390x",
            ),
            mock.patch.object(
                cross_linux,
                "load_remote_execution_containers",
                return_value=containers,
            ),
            redirect_stdout(stdout),
        ):
            rc = runner.run_hermetic_container(
                "/usr/bin/bazel",
                [
                    "build",
                    "--config=linux-s390x-rhel9-cross-rbe",
                    "--config=public-release-local",
                    "install-dist-test",
                ],
                env={
                    "MONGO_HERMETIC_CONTAINER_DRY_RUN": "1",
                    "MONGO_HERMETIC_CONTAINER_DISTRO": "rhel9",
                    "MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE": "docker://example.invalid/foreign@sha256:456",
                },
            )

        self.assertEqual(rc, 0)
        dry_run = json.loads(stdout.getvalue().splitlines()[-1])
        host_args = dry_run["linux_cross_host_rbe"]["args"]
        self.assertIn("--platforms=//bazel/platforms:rhel9_s390x", host_args)
        self.assertIn("--remote_executor=", host_args)
        self.assertIn("--modify_execution_info=.*=+no-cache", host_args)
        self.assertNotIn("--remote_cache=", host_args)
        self.assertIn("--strategy=CppCompile=persistent-container,local", host_args)
        self.assertNotIn("--strategy=CppCompile=remote", host_args)
        self.assertNotIn("foreign@sha256:456", json.dumps(dry_run))
        self.assertNotIn("--override_module=protobuf=", json.dumps(dry_run))
        self.assertNotIn("--override_module=grpc=", json.dumps(dry_run))

    def test_run_hermetic_container_release_cross_build_on_exec_host_stays_cross(self):
        # Waterfall s390x release builds run on the ARM64 cross-compile distro. There is
        # no native s390x toolchain there, so release-local must keep the cross
        # toolchain and run every action locally instead of on RBE.
        containers = {"rhel10": {"container-url": "docker://example.invalid/native@sha256:123"}}
        stdout = StringIO()

        with (
            mock.patch.object(platform, "system", return_value="Linux"),
            mock.patch.object(
                cross_linux,
                "normalize_arch",
                return_value="aarch64",
            ),
            mock.patch.object(
                cross_linux,
                "load_remote_execution_containers",
                return_value=containers,
            ),
            mock.patch.object(
                cross_linux,
                "_linux_cross_module_override_args",
                return_value=["--override_module=protobuf=/tmp/protobuf-overlay"],
            ),
            redirect_stdout(stdout),
        ):
            rc = runner.run_hermetic_container(
                "/usr/bin/bazel",
                [
                    "build",
                    "--config=linux-s390x-rhel10-cross-rbe-arm64",
                    "--config=public-release-local",
                    "archive-dist-test-stripped",
                    # Cleared selectors injected by tools/bazel for native release-local
                    # builds must not win over the cross selection.
                    "--repo_env=MONGO_WASI_SDK_EXEC_ARCH=",
                    "--repo_env=MONGO_LINUX_CROSS_TOOLCHAIN=",
                    *constants.RELEASE_LOCAL_SAFETY_SUFFIX,
                ],
                env={
                    "MONGO_HERMETIC_CONTAINER_DRY_RUN": "1",
                    "MONGO_HERMETIC_CONTAINER_DISTRO": "rhel10",
                },
            )

        def last_value(prefix: str) -> str | None:
            values = [arg.removeprefix(prefix) for arg in host_args if arg.startswith(prefix)]
            return values[-1] if values else None

        self.assertEqual(rc, 0)
        dry_run = json.loads(stdout.getvalue().splitlines()[-1])
        host_args = dry_run["linux_cross_host_rbe"]["args"]
        self.assertNotIn("--platforms=//bazel/platforms:rhel10_s390x", host_args)
        self.assertNotIn("--extra_toolchains=", host_args)
        self.assertNotIn("--define=MONGO_IBM_CROSS=0", host_args)
        self.assertIn("--extra_execution_platforms=//bazel/platforms:rhel10_arm64_cross", host_args)
        self.assertEqual(
            last_value("--repo_env=MONGO_LINUX_CROSS_TOOLCHAIN="),
            "rhel10_s390x_on_rhel10_aarch64",
        )
        self.assertEqual(last_value("--repo_env=MONGO_WASI_SDK_EXEC_ARCH="), "aarch64")
        self.assertEqual(last_value("--repo_env=MONGO_BAZEL_CROSS_LINUX_PYTHON_ARCH="), "aarch64")
        self.assertEqual(last_value("--define=MONGO_IBM_CROSS="), "1")
        self.assertIn("--override_module=protobuf=/tmp/protobuf-overlay", host_args)
        self.assertEqual(last_value("--remote_executor="), "")
        self.assertEqual(last_value("--spawn_strategy="), "local")
        self.assertEqual(last_value("--remote_download_outputs="), "all")
        self.assertIn("--noremote_accept_cached", host_args)
        self.assertIn("--modify_execution_info=.*=+no-cache", host_args)
        for mnemonic in ("CppCompile", "Rustc", "IdlcGenerator", "Genrule", "CppLink"):
            with self.subTest(mnemonic=mnemonic):
                self.assertEqual(
                    last_value(f"--strategy={mnemonic}="), "persistent-container,local"
                )
        self.assertFalse(any(arg.startswith("--strategy_regexp=") for arg in host_args))
        self.assertEqual(
            tuple(host_args[-len(constants.RELEASE_LOCAL_SAFETY_SUFFIX) :]),
            constants.RELEASE_LOCAL_SAFETY_SUFFIX,
        )

    def test_run_hermetic_container_uses_native_container_for_linux_cross_link(self):
        containers = {"rhel9": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}}
        container_config = {
            "image": "quay.io/mongodb/rbe@sha256:abc123",
            "container_name": "mongo_linux_action_rhel9_aarch64_example",
        }

        with (
            tempfile.TemporaryDirectory() as temp_dir,
            mock.patch.object(platform, "system", return_value="Linux"),
            mock.patch.object(
                cross_linux,
                "normalize_arch",
                return_value="s390x",
            ),
            mock.patch.object(
                cross_linux,
                "load_remote_execution_containers",
                return_value=containers,
            ),
            mock.patch.object(
                runner,
                "_linux_cross_module_override_args",
                return_value=[
                    "--override_module=protobuf=/tmp/protobuf-overlay",
                    "--override_module=grpc=/tmp/grpc-overlay",
                ],
            ),
            mock.patch.object(
                runner,
                "_select_linux_container_runtime",
                return_value=("/usr/bin/podman", ""),
            ) as select_runtime,
            mock.patch.object(
                runner,
                "_linux_host_container_config",
                return_value=container_config,
            ),
            mock.patch.object(
                container_actions,
                "ensure_container_image",
                return_value=True,
            ) as ensure_image,
            mock.patch.object(
                runner,
                "_bazel_output_base",
                return_value=pathlib.Path(temp_dir) / "output-base",
            ),
            mock.patch.object(
                runner,
                "_write_linux_container_actions_config_unlocked",
                return_value=(
                    pathlib.Path(temp_dir) / "output-base" / "config.json",
                    container_config,
                ),
            ) as write_config,
            mock.patch.object(
                runner,
                "_ensure_linux_action_container",
                return_value=(True, ""),
            ) as ensure_container,
            mock.patch.object(
                runner,
                "_run_direct",
                return_value=0,
            ) as run_direct,
        ):
            rc = runner.run_hermetic_container(
                "/usr/bin/bazel",
                ["build", "--config=linux-s390x-cross-rbe", "install-dist-test"],
                env={
                    "MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE": ("quay.io/example/foreign@sha256:456"),
                },
            )

        self.assertEqual(rc, 0)
        select_runtime.assert_called_once()
        ensure_image.assert_called_once_with("/usr/bin/podman", "quay.io/mongodb/rbe@sha256:abc123")
        write_config.assert_called_once()
        self.assertEqual(
            write_config.call_args.args[1]["HERMETIC_CONTAINER_DOCKER_COMMAND"],
            "/usr/bin/podman",
        )
        self.assertNotIn(
            "MONGO_LINUX_CROSS_RBE_CONTAINER_IMAGE",
            write_config.call_args.args[1],
        )
        self.assertNotIn("MONGO_HERMETIC_CONTAINER_IMAGE", write_config.call_args.args[1])
        ensure_container.assert_called_once()
        run_direct.assert_called_once()
        host_args = run_direct.call_args.args[1]
        self.assertIn("--strategy=CppCompile=remote", host_args)
        self.assertIn("--override_module=protobuf=/tmp/protobuf-overlay", host_args)
        self.assertIn("--override_module=grpc=/tmp/grpc-overlay", host_args)
        self.assertIn("--strategy=CppLink=persistent-container,local", host_args)
        self.assertNotIn("--strategy=CppLink=remote", host_args)
        self.assertIn("--remote_upload_local_results=false", host_args)
        for mnemonic in (
            "CppArchive",
            "CppArchiveDist",
            "ExtractDebugInfo",
            "StripDebugInfo",
            "ObjcopyEmbedData",
            "CcGenerateIntermediateDwp",
            "CcGenerateDwp",
            "GdbGenerateIndex",
            "GdbApplyIndex",
        ):
            with self.subTest(mnemonic=mnemonic):
                self.assertIn(f"--strategy={mnemonic}=persistent-container,local", host_args)
                self.assertNotIn(f"--strategy={mnemonic}=remote", host_args)
        self.assertIn("--strategy=ConfigHeaderGen=remote", host_args)
        self.assertIn("--strategy=WasmAotCompile=remote,persistent-container,local", host_args)
        self.assertIn(
            r"--strategy_regexp=.*Linking .*\[for tool\].*=remote",
            host_args,
        )
        self.assertNotIn(r"--strategy_regexp=.*Linking .*wasm.*=remote", host_args)
        self.assertGreater(
            host_args.index(r"--strategy_regexp=.*Linking .*\[for tool\].*=remote"),
            host_args.index("--strategy=CppLink=persistent-container,local"),
        )


class WindowsCrossSysrootTest(CrossPlanningTestCase):
    def test_automatic_cross_alias_is_materialized_before_host_configs_are_disabled(self):
        with tempfile.TemporaryDirectory() as directory:
            rc_path = pathlib.Path(directory) / "cross.bazelrc"
            rc_path.write_text(
                "common --enable_platform_specific_config=true\n"
                "common:windows --config=host-cross\n"
                "common:host-cross --config=windows-cross-x86_64\n"
                "common:host-cross --//bazel/config:debug_symbols=False\n"
                "common:host-cross --repo_env=USER_CROSS_POLICY=retained\n"
                "common:windows-cross-x86_64 --platforms=//bazel/platforms:windows_x86_64_cross\n",
                encoding="utf-8",
            )
            for flags, env in [
                ([], {}),
                ([], {"MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "0"}),
                (["--config=windows-cross-x86_64"], {}),
            ]:
                args = [f"--bazelrc={rc_path}", "build", *flags, "+stdx_test"]
                with (
                    self.subTest(flags=flags, env=env),
                    mock.patch.object(platform, "system", return_value="Windows"),
                    mock.patch.object(
                        runner,
                        "_prepare_windows_cross_env",
                        side_effect=lambda args, env, root, system: env,
                    ),
                    mock.patch.object(runner, "_write_cross_host_action_config"),
                    mock.patch.object(
                        runner,
                        "_prepare_windows_container_actions",
                        side_effect=lambda args, env, resources: (args, 0),
                    ) as prepare,
                    mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
                ):
                    self.assertEqual(runner.run_hermetic_container("bazel", args, env), 0)
                    prepare.assert_called_once()
                    host_args = run_direct.call_args.args[1]
                    self.assertIn("--config=windows-cross-x86_64", host_args)
                    self.assertIn("--noenable_platform_specific_config", host_args)
                    self.assertIn(
                        "--//bazel/config:windows_cross_local_container_actions=True", host_args
                    )
                    options = bazelrc._bazel_effective_options(host_args, env, constants.REPO_ROOT)
                    self.assertIn("--//bazel/config:debug_symbols=False", options)
                    self.assertIn("--repo_env=USER_CROSS_POLICY=retained", options)

    def test_local_execution_policies_use_windows_cross_container(self):
        with tempfile.TemporaryDirectory() as directory:
            rc_path = pathlib.Path(directory) / "local.bazelrc"
            rc_path.write_text("common:offline --config=no-remote-exec\n", encoding="utf-8")
            for startup_flags, flags in [
                ([], ["--config=local"]),
                ([], ["--config", "no-remote-exec"]),
                ([], ["--remote_executor="]),
                ([], ["--remote_executor", ""]),
                ([f"--bazelrc={rc_path}"], ["--config=offline"]),
                ([], ["--//bazel/config:build_enterprise=False", "--config=local"]),
                ([], ["--config=windows-cross-x86_64", "--config=local"]),
                ([], ["--config=windows_unittest", "--config=local"]),
            ]:
                for command in ["build", "test", "run"]:
                    with self.subTest(flags=flags, command=command):
                        args = [*startup_flags, command, *flags, "+stdx_test"]
                        with (
                            mock.patch.object(platform, "system", return_value="Windows"),
                            mock.patch.object(
                                runner,
                                "_prepare_windows_cross_env",
                                side_effect=lambda args, env, root, system: env,
                            ) as prepare_env,
                            mock.patch.object(runner, "_write_cross_host_action_config"),
                            mock.patch.object(
                                runner,
                                "_prepare_windows_container_actions",
                                side_effect=lambda args, env, resources: (args, 0),
                            ) as prepare,
                            mock.patch.object(
                                runner, "_run_windows_cross_host_binary", return_value=0
                            ),
                            mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
                        ):
                            self.assertEqual(runner.run_hermetic_container("bazel", args, {}), 0)
                        prepare_env.assert_called_once()
                        prepare.assert_called_once()
                        host_args = run_direct.call_args.args[1]
                        self.assertIn("--config=windows-cross-x86_64", host_args)
                        self.assertEqual(
                            cross_windows._windows_action_strategies(host_args)["CppCompile"],
                            "persistent-container",
                        )
                        self.assertEqual(
                            cross_windows._windows_action_strategies(host_args)["CppLink"],
                            "persistent-container",
                        )
                        self.assertEqual(
                            cross_windows._windows_action_strategies(host_args)["TestRunner"],
                            "standalone",
                        )

    def test_rc_native_platforms_keep_windows_commands_local(self):
        with tempfile.TemporaryDirectory() as directory:
            rc_path = pathlib.Path(directory) / "native.bazelrc"
            for rc_contents, flags in [
                ("common --platforms=@local_config_platform//:host\n", []),
                ("build --platforms=@internal_platforms_do_not_use//host\n", []),
                (
                    "common --enable_platform_specific_config=true\n"
                    "build:windows --platforms=@local_config_platform//:host\n",
                    [],
                ),
                (
                    "build:native-win --platforms=@local_config_platform//:host\n"
                    "common:native-alias --config=native-win\n",
                    ["--config=native-alias"],
                ),
            ]:
                rc_path.write_text(rc_contents, encoding="utf-8")
                for command in ["build", "test", "fetch", "cquery", "aquery", "run"]:
                    with self.subTest(rc_contents=rc_contents, command=command):
                        args = [f"--bazelrc={rc_path}", command, *flags, "+stdx_test"]
                        env = {"MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "1"}
                        self.assertEqual(
                            runner.select_integration_mode(args=args, env=env, system="Windows"),
                            config_module.IntegrationMode.DIRECT,
                        )
                        with (
                            mock.patch.object(platform, "system", return_value="Windows"),
                            mock.patch.object(
                                runner, "_prepare_windows_container_actions"
                            ) as prepare,
                            mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
                        ):
                            rc = runner.run_hermetic_container("bazel", args, env)
                        self.assertEqual(rc, 0)
                        prepare.assert_not_called()
                        run_direct.assert_called_once()
                        expected_args = runner._bazel_args_with_native_install_strategy(args)
                        self.assertEqual(run_direct.call_args.args[1], expected_args)

    def test_explicit_native_bazelrc_keeps_windows_build_local(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            rc_path = pathlib.Path(temp_dir) / "native.bazelrc"
            rc_path.write_text("common --config=windows-native\n", encoding="utf-8")
            args = [f"--bazelrc={rc_path}", "build", "//target"]
            env = {
                "MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "1",
                "MONGO_WINDOWS_CROSS_SYSROOT_URL": "https://example.invalid/sysroot.tar.xz",
                "MONGO_WINDOWS_CROSS_SYSROOT_SHA256": "abc",
            }
            with (
                mock.patch.object(platform, "system", return_value="Windows"),
                mock.patch.object(runner, "_prepare_windows_cross_env") as prepare_env,
                mock.patch.object(runner, "_prepare_windows_container_actions") as prepare,
                mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
            ):
                rc = runner.run_hermetic_container("bazel", args, env)

            self.assertEqual(rc, 0)
            prepare_env.assert_not_called()
            prepare.assert_not_called()
            run_direct.assert_called_once()
            self.assertIn(f"--bazelrc={rc_path}", run_direct.call_args.args[1])

    def test_run_hermetic_container_uses_windows_cross_host_wrapper_build(self):
        containers = {
            "amazon_linux_2023": {"container-url": "docker://quay.io/mongodb/rbe@sha256:abc123"}
        }

        with (
            mock.patch.object(platform, "system", return_value="Windows"),
            mock.patch.object(
                cross_windows,
                "load_remote_execution_containers",
                return_value=containers,
            ),
            mock.patch.object(runner, "_docker_daemon_status") as docker_status,
            mock.patch.object(runner, "_write_cross_host_action_config"),
            mock.patch.object(
                runner,
                "_prepare_windows_container_actions",
                side_effect=lambda args, env, resources: (args, 0),
            ) as prepare,
            mock.patch.object(runner, "_run_direct", return_value=0) as run_direct,
        ):
            rc = runner.run_hermetic_container(
                "C:/bazel.exe",
                ["build", "install-dist-test"],
                env={
                    "MONGO_HERMETIC_CONTAINER_GIT_LAYER": "0",
                    "MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "1",
                    "MONGO_WINDOWS_CROSS_SYSROOT_URL": "https://example.invalid/sysroot.tar.xz",
                    "MONGO_WINDOWS_CROSS_SYSROOT_SHA256": "abc123",
                },
            )

        self.assertEqual(rc, 0)
        docker_status.assert_not_called()
        run_direct.assert_called_once()
        self.assertEqual(run_direct.call_args.args[0], "C:/bazel.exe")
        host_args = run_direct.call_args.args[1]
        self.assertEqual(host_args[cross_windows._bazel_command_index(host_args)], "build")
        self.assertIn(f"--config={cross_windows.WINDOWS_CROSS_CONFIG}", host_args)
        self.assertIn("install-dist-test", host_args)
        self.assertIn("--remote_executor=grpcs://sodalite.cluster.engflow.com", host_args)
        self.assertIn("--strategy=CppCompile=remote", host_args)
        self.assertIn("--strategy=CppLink=persistent-container", host_args)
        prepare.assert_called_once()
        self.assertIn("--strategy=IdlcGenerator=remote", host_args)
        self.assertIn("--strategy=WindowsRC=remote", host_args)

    def test_reads_pinned_windows_repo_envs_from_bazelrc_and_args(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            repo_root.joinpath(".bazelrc").write_text(
                'common:windows --repo_env=BAZEL_VC="C:/VS/VC"\n'
                "common:windows --repo_env=BAZEL_VC_FULL_VERSION=14.44.35207\n"
                "common:windows --repo_env=BAZEL_WINSDK_FULL_VERSION=10.0.20348.0\n",
                encoding="utf-8",
            )

            values = cross_windows._windows_cross_repo_env_values(
                [
                    "build",
                    "--config=windows-cross-x86_64",
                    "--repo_env=BAZEL_WINSDK_FULL_VERSION=10.0.26100.0",
                ],
                {},
                repo_root,
            )

            self.assertEqual(values["BAZEL_VC"], "C:/VS/VC")
            self.assertEqual(values["BAZEL_VC_FULL_VERSION"], "14.44.35207")
            self.assertEqual(values["BAZEL_WINSDK_FULL_VERSION"], "10.0.26100.0")

    def test_prepares_generated_sysroot_from_pinned_host_layout(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            vc_version = "14.44.35207"
            sdk_version = "10.0.20348.0"
            vc_path = repo_root / "VS" / "VC"
            sdk_root = repo_root / "Windows Kits" / "10"
            env = {
                "BAZEL_VC": str(vc_path),
                "BAZEL_VC_FULL_VERSION": vc_version,
                "BAZEL_WINSDK_FULL_VERSION": sdk_version,
                "MONGO_WINDOWS_CROSS_WINSDK_ROOT": str(sdk_root),
            }
            spec = cross_windows._windows_cross_sysroot_spec(env)
            for relative, source in spec.sources.items():
                source.mkdir(parents=True)
                source.joinpath("sentinel.txt").write_text(relative, encoding="utf-8")

            prepared = cross_windows._prepare_windows_cross_env(
                ["build", "--config=windows-cross-x86_64", "install-dist-test"],
                env,
                repo_root,
                "Windows",
            )

            sysroot_path = pathlib.Path(prepared["MONGO_WINDOWS_CROSS_SYSROOT_PATH"])
            self.assertIn(f"msvc-{vc_version}", sysroot_path.name)
            self.assertIn(f"winsdk-{sdk_version}", sysroot_path.name)
            self.assertEqual(prepared["BAZEL_VC_FULL_VERSION"], vc_version)
            self.assertEqual(prepared["BAZEL_WINSDK_FULL_VERSION"], sdk_version)
            self.assertEqual(prepared["MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE"], "")
            for relative in spec.sources:
                self.assertTrue((sysroot_path / relative / "sentinel.txt").is_file())

    def test_windows_cross_env_preserves_explicit_docker_host_mode(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            sysroot_path = repo_root / "existing-sysroot"
            sysroot_path.mkdir()
            env = {
                "MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE": "desktop",
                "MONGO_WINDOWS_CROSS_SYSROOT_PATH": str(sysroot_path),
            }

            prepared = cross_windows._prepare_windows_cross_env(
                ["build", f"--config={cross_windows.WINDOWS_CROSS_CONFIG}"],
                env,
                repo_root,
                "Windows",
            )

            self.assertEqual(prepared["MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE"], "desktop")

    def test_explicit_sysroot_path_skips_host_generation(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            sysroot_path = repo_root / "existing-sysroot"
            sysroot_path.mkdir()
            env = {"MONGO_WINDOWS_CROSS_SYSROOT_PATH": str(sysroot_path)}

            prepared = cross_windows._prepare_windows_cross_env(
                ["build", "--config=windows-cross-x86_64"],
                env,
                repo_root,
                "Windows",
            )

            self.assertEqual(prepared["MONGO_WINDOWS_CROSS_SYSROOT_PATH"], str(sysroot_path))

    def test_sysroot_archive_skips_host_generation(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            env = {
                "MONGO_WINDOWS_CROSS_SYSROOT_URL": "https://example.invalid/sysroot.tar.xz",
                "MONGO_WINDOWS_CROSS_SYSROOT_SHA256": "abc123",
            }

            prepared = cross_windows._prepare_windows_cross_env(
                ["build", f"--config={cross_windows.WINDOWS_CROSS_CONFIG}"],
                env,
                repo_root,
                "Windows",
            )

            self.assertNotIn("MONGO_WINDOWS_CROSS_SYSROOT_PATH", prepared)

    def test_sysroot_archive_repo_env_skips_host_generation(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)

            prepared = cross_windows._prepare_windows_cross_env(
                [
                    "build",
                    f"--config={cross_windows.WINDOWS_CROSS_CONFIG}",
                    "--repo_env=MONGO_WINDOWS_CROSS_SYSROOT_URL=https://example.invalid/sysroot.tar.xz",
                    "--repo_env=MONGO_WINDOWS_CROSS_SYSROOT_SHA256=abc123",
                ],
                {},
                repo_root,
                "Windows",
            )

            self.assertNotIn("MONGO_WINDOWS_CROSS_SYSROOT_PATH", prepared)

    def test_sysroot_archive_bazelrc_repo_env_skips_host_generation(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            repo_root.joinpath(".bazelrc").write_text(
                "common:windows-cross-x86_64 "
                "--repo_env=MONGO_WINDOWS_CROSS_SYSROOT_URL=https://example.invalid/sysroot.tar.xz\n"
                "common:windows-cross-x86_64 "
                "--repo_env=MONGO_WINDOWS_CROSS_SYSROOT_SHA256=abc123\n",
                encoding="utf-8",
            )

            prepared = cross_windows._prepare_windows_cross_env(
                ["build", f"--config={cross_windows.WINDOWS_CROSS_CONFIG}"],
                {},
                repo_root,
                "Windows",
            )

            self.assertNotIn("MONGO_WINDOWS_CROSS_SYSROOT_PATH", prepared)


class WindowsPersistentContainerPlanningTest(CrossPlanningTestCase):
    containers = {"ubuntu24": {"container-url": "docker://example.com/image@sha256:abc"}}

    def test_wasm_aot_uses_linux_execution_for_windows_target(self):
        for flags, expected in (
            ([], "remote"),
            (["--config=remote_link"], "remote"),
            (["--config=local"], "persistent-container"),
            (["--config=no-remote-exec"], "persistent-container"),
        ):
            with self.subTest(flags=flags):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    ["build", *flags, "//src/mongo/scripting/mozjs/wasm:aot_compile_mozjs_wasm"],
                    {},
                    self.containers,
                )
                self.assertEqual(
                    cross_windows._windows_action_strategies(args)["WasmAotCompile"], expected
                )

    def test_automatic_local_alias_preserves_container_and_cache_policy(self):
        with tempfile.TemporaryDirectory() as directory:
            rc = pathlib.Path(directory) / "auto.bazelrc"
            rc.write_text(
                "common --enable_platform_specific_config\n"
                "common:windows --config=offline\n"
                "common:offline --config=local\n"
                "common:local --remote_executor=\n"
                "common:local --remote_cache=\n"
                "common:local --remote_downloader=\n"
                "common:local --tls_client_certificate=\n"
                "common:offline --repo_env=USER_SETTING=preserved\n",
                encoding="utf-8",
            )
            for flags in [[], ["--config=windows-cross-x86_64"]]:
                with self.subTest(flags=flags):
                    args = cross_windows._bazel_args_with_default_windows_cross_config(
                        [f"--bazelrc={rc}", "build", *flags, "//target"],
                        {},
                        "Windows",
                    )
                    planned = cross_windows._windows_cross_host_wrapper_action_args(
                        args, {}, self.containers
                    )
                    options = bazelrc._bazel_effective_options(planned, {}, constants.REPO_ROOT)
                    self.assertIn("--repo_env=USER_SETTING=preserved", options)
                    for flag in [
                        "--remote_cache=",
                        "--remote_downloader=",
                        "--tls_client_certificate=",
                    ]:
                        self.assertIn(flag, options)
                    self.assertEqual(
                        cross_windows._windows_action_strategies(planned)["CppCompile"],
                        "persistent-container",
                    )

    def test_native_and_cross_configs_cannot_be_combined(self):
        for flags in [
            ["--config=windows-native", "--config=windows-cross-x86_64"],
            ["--config=windows-cross-x86_64", "--config=windows-native"],
        ]:
            with (
                self.subTest(flags=flags),
                self.assertRaisesRegex(RuntimeError, "cannot be used together"),
            ):
                runner.select_integration_mode(
                    args=["build", *flags, "//target"], env={}, system="Windows"
                )

    def test_local_cross_build_executes_linux_actions_in_container(self):
        for flags, env in [
            (["--config=local"], {}),
            (["--config=no-remote-exec"], {}),
            (["--remote_executor="], {}),
            (["--config=windows_unittest", "--config=local"], {}),
            (
                [
                    "--config=remote_link",
                    "--config=local",
                    "--strategy=CppCompile=remote",
                    "--strategy=StripDebugInfo=remote",
                    "--strategy=TestRunner=remote",
                ],
                {},
            ),
            (["--config=public-release-local"], {"EVERGREEN_REMOTE_EXEC": "on"}),
            ([], {"MONGO_WINDOWS_CROSS_LOCAL_CONTAINER_ONLY": "1"}),
        ]:
            with self.subTest(flags=flags, env=env):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    ["build", *flags, "//target"],
                    env,
                    self.containers,
                )
                strategies = cross_windows._windows_action_strategies(args, env)
                for mnemonic in [
                    "CppCompile",
                    "CppArchive",
                    "CppLink",
                    "Genrule",
                    "IdlcGenerator",
                    "ConfigHeaderGen",
                    "TemplateRenderer",
                    "Rustc",
                    "RustcMetadata",
                    "CargoBuildScriptRun",
                    "CargoBuildScriptCopy",
                    "WindowsRC",
                    "PackageZip",
                    "WasmAotCompile",
                ]:
                    self.assertEqual(strategies[mnemonic], "persistent-container")
                for mnemonic in (
                    "MongoInstallRule",
                    "CertificateGenerator",
                    "ExtractCertificateGenerationYear",
                    "MongoPrettyPrinterTestCreation",
                    "EmbedPublicKeyHeader",
                    "GpgExportArmored",
                    "GpgSign",
                ):
                    self.assertEqual(strategies.get(mnemonic), "local", mnemonic)
                self.assertEqual(strategies["WixCandle"], "local")
                self.assertEqual(strategies["StripDebugInfo"], "local")
                self.assertEqual(strategies["TestRunner"], "standalone")
                self.assertTrue(cross_windows._windows_container_actions_requested(args))
                options = bazelrc._bazel_effective_options(args, env, constants.REPO_ROOT)
                self.assertTrue(bazelrc._remote_execution_disabled_for_options(options))
                self.assertIn("--spawn_strategy=persistent-container", args)
                self.assertEqual(
                    [arg for arg in options if arg.startswith("--//bazel/config:remote_link=")][-1],
                    "--//bazel/config:remote_link=False",
                )

    def test_remote_cross_build_keeps_host_python_actions_local(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "//target"], {}, self.containers
        )
        strategies = cross_windows._windows_action_strategies(args)
        for mnemonic in (
            "CertificateGenerator",
            "ExtractCertificateGenerationYear",
            "MongoPrettyPrinterTestCreation",
            "EmbedPublicKeyHeader",
            "GpgExportArmored",
            "GpgSign",
        ):
            self.assertEqual(strategies.get(mnemonic), "local", mnemonic)

    def test_windows_native_is_explicit_opt_in(self):
        for command in ["build", "test", "run", "fetch", "cquery", "aquery"]:
            args = [command, "--config=windows-native", "+stdx_test"]
            with self.subTest(command=command):
                self.assertEqual(
                    runner.select_integration_mode(args=args, env={}, system="Windows"),
                    config_module.IntegrationMode.DIRECT,
                )
                self.assertEqual(
                    cross_windows._bazel_args_with_default_windows_cross_config(
                        args, {}, "Windows"
                    ),
                    args,
                )

    def test_cross_unittest_profile_enables_remote_links(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["test", "--config=windows_unittest", "//src/mongo/stdx:stdx_test"],
            {},
            self.containers,
        )
        self.assertIn("--config=remote_link", args)
        self.assertIn("--strategy=CppLink=remote", args)
        self.assertIn("--strategy=TestRunner=standalone", args)

    def test_linux_build_tools_default_to_remote_execution(self):
        for link_options in ([], ["--config=remote_link"]):
            with self.subTest(link_options=link_options):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    ["build", *link_options, "//src/mongo/scripting/mozjs/wasm:mozjs_wasm_api"],
                    {},
                    self.containers,
                )
                self.assertIn("--spawn_strategy=remote,local", args)
                self.assertNotIn("--spawn_strategy=local", args)
                self.assertIn("--strategy=MongoInstallRule=local", args)
                self.assertIn("--strategy=TestRunner=standalone", args)

    def test_linux_shell_genrules_execute_remotely(self):
        for link_options in ([], ["--config=remote_link"]):
            with self.subTest(link_options=link_options):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    ["build", *link_options, "//src/third_party/mozjs:mozjs"],
                    {},
                    self.containers,
                )
                self.assertIn("--shell_executable=/bin/bash", args)
                # The Windows client cannot run the Linux shell selected for genrules.
                self.assertIn("--strategy=Genrule=remote", args)

    def test_unix_root_preserves_startup_options_and_is_idempotent(self):
        original = [
            "--host_jvm_args=-Xmx2g",
            "build",
            "//target",
            "--repo_env=MONGO_BAZEL_WINDOWS_UNIX_ROOT=C:/old-root",
        ]
        planned = cross_windows._windows_cross_host_wrapper_action_args(
            original, {}, self.containers
        )
        repeated = cross_windows._windows_cross_host_wrapper_action_args(
            planned, {}, self.containers
        )
        option = "--host_jvm_args=-Dbazel.windows_unix_root=C:/bazel-linux"
        self.assertIn(original[0], repeated)
        self.assertEqual(repeated.count(option), 1)
        self.assertLess(repeated.index(option), repeated.index("build"))
        self.assertEqual(
            cross_windows._repo_env_overrides_from_args(repeated)["MONGO_BAZEL_WINDOWS_UNIX_ROOT"],
            cross_windows.WINDOWS_CROSS_UNIX_ROOT,
        )

    def test_local_git_layer_is_rejected_before_planning_remote_actions(self):
        for source in ("environment", "repo_env"):
            with self.subTest(source=source):
                args = ["build", "//target"]
                env = {"MONGO_HERMETIC_CONTAINER_DRY_RUN": "1"}
                if source == "environment":
                    env[constants.HERMETIC_CONTAINER_GIT_LAYER_ENV] = "1"
                else:
                    args.append(f"--repo_env={constants.HERMETIC_CONTAINER_GIT_LAYER_ENV}=1")
                with self.assertRaisesRegex(RuntimeError, "published.*image"):
                    cross_windows._windows_cross_host_wrapper_action_args(
                        args, env, self.containers
                    )

    def test_evergreen_windows_build_links_remotely_on_x86_64(self):
        env = {"EVERGREEN_REMOTE_EXEC": "on"}
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "--config=evg", "//src/..."], env, self.containers
        )

        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_EXEC_ARCH=x86_64", args)
        self.assertIn("--remote_default_exec_properties=Pool=x86_64", args)
        self.assertIn("--//bazel/config:remote_link=True", args)
        strategies = cross_windows._windows_action_strategies(args, env)
        self.assertEqual(strategies["CppCompile"], "remote")
        self.assertEqual(strategies["CppLink"], "remote")
        self.assertEqual(strategies["CppArchive"], "remote")
        self.assertEqual(strategies["PackageZip"], "local")
        self.assertEqual(strategies["WixLight"], "local")
        self.assertEqual(strategies["TestRunner"], "standalone")
        self.assertFalse(cross_windows._windows_container_actions_requested(args))

    def test_evergreen_windows_compiledb_keeps_replay_container(self):
        env = {"EVERGREEN_REMOTE_EXEC": "on"}
        repo_rc = f"--bazelrc={constants.REPO_ROOT / '.bazelrc'}"
        for config in ("compiledb", "compiledb-aspect"):
            with self.subTest(config=config):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    [repo_rc, "build", f"--config={config}", "//src/..."], env, self.containers
                )
                strategies = cross_windows._windows_action_strategies(args, env)
                self.assertEqual(strategies["CppCompile"], "remote")
                self.assertEqual(strategies["CppLink"], "persistent-container")
                self.assertTrue(cross_windows._windows_container_actions_requested(args))

    def test_remote_link_bypasses_container_preflight(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "--config=remote_link", "//target"],
            {},
            self.containers,
        )
        self.assertIn("--strategy=CppLink=remote", args)
        self.assertFalse(cross_windows._windows_container_actions_requested(args))
        self.assertFalse(any(a.startswith("--experimental_persistent_container_") for a in args))

    def test_explicit_strategy_override_bypasses_container_preflight(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "--strategy=CppLink=remote", "--strategy=PackageZip=local", "//target"],
            {},
            self.containers,
        )
        self.assertFalse(cross_windows._windows_container_actions_requested(args))
        self.assertFalse(
            cross_windows._windows_container_actions_requested(
                ["run", "//target", "--", "--strategy=CppLink=persistent-container"]
            )
        )

    def test_two_token_strategy_override_preserves_last_value_precedence(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "--strategy", "CppLink=remote", "--strategy", "PackageZip=local", "//target"],
            {},
            self.containers,
        )
        self.assertFalse(cross_windows._windows_container_actions_requested(args))
        self.assertTrue(
            cross_windows._windows_container_actions_requested(
                [*args, "--strategy", "CppLink=persistent-container,remote"]
            )
        )
        self.assertFalse(
            cross_windows._windows_container_actions_requested(
                [*args, "--", "--strategy", "CppLink=persistent-container"]
            )
        )

    def test_package_zip_requires_container_when_link_strategy_is_overridden(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["build", "--strategy=CppLink=remote", "//target"], {}, self.containers
        )
        self.assertIn("--strategy=PackageZip=persistent-container", args)
        self.assertTrue(cross_windows._windows_container_actions_requested(args))

    def test_zip_source_only_inputs_follow_the_effective_strategy(self):
        cases = [
            ([], True),
            (["--config=remote_link"], False),
            (["--strategy=PackageZip=local"], False),
            (["--strategy", "PackageZip=local"], False),
            (["--strategy=PackageZip=persistent-container,local"], False),
            (["--strategy=PackageZip=local", "--strategy=PackageZip=persistent-container"], True),
            (["--strategy=CppLink=remote"], True),
            (["--", "--strategy=PackageZip=local"], True),
            (
                [
                    "--strategy=PackageZip=local",
                    "--//bazel/config:windows_cross_zip_source_only=True",
                ],
                False,
            ),
        ]
        for options, source_only in cases:
            with self.subTest(options=options):
                args = cross_windows._windows_cross_host_wrapper_action_args(
                    ["build", "//target", *options], {}, self.containers
                )
                command_args = args[: args.index("--")] if "--" in args else args
                settings = [
                    arg
                    for arg in command_args
                    if arg.startswith("--//bazel/config:windows_cross_zip_source_only=")
                ]
                self.assertTrue(settings)
                self.assertEqual(
                    settings[-1], f"--//bazel/config:windows_cross_zip_source_only={source_only}"
                )

    def test_zip_native_strategy_from_bazelrc_retains_runfiles(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            bazelrc = pathlib.Path(temp_dir) / "native-zip.bazelrc"
            bazelrc.write_text("build:native_zip --strategy=PackageZip=local\n", encoding="utf-8")
            args = cross_windows._windows_cross_host_wrapper_action_args(
                [
                    f"--bazelrc={bazelrc}",
                    "build",
                    "--config=native_zip",
                    "--strategy=CppLink=remote",
                    "//target",
                ],
                {},
                self.containers,
            )
            self.assertIn("--//bazel/config:windows_cross_zip_source_only=False", args)
            self.assertFalse(cross_windows._windows_container_actions_requested(args))

    def test_repository_path_overrides_are_mounted(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            config = cross_windows._windows_container_actions_config(
                [
                    f"--output_base={temp_dir}/output",
                    "build",
                    "--repo_env=MONGO_WINDOWS_CROSS_LLVM_PATH=D:/llvm",
                ],
                {"MONGO_WINDOWS_CROSS_LLVM_PATH": "C:/old-llvm"},
                self.containers,
                pathlib.Path(temp_dir),
            )
        self.assertIn("D:/llvm", config["mount_paths"])
        self.assertNotIn("C:/old-llvm", config["mount_paths"])
        self.assertIn(
            "d", cross_windows.windows_action_runner._drive_letters(config["mount_paths"])
        )

    def test_execution_platform_uses_selected_image_and_pool(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            [
                "build",
                "--repo_env=MONGO_WINDOWS_CROSS_RBE_CONTAINER_IMAGE=docker://example.com/custom@sha256:def",
                "--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=custom-x64-pool",
            ],
            {},
            self.containers,
        )
        self.assertIn("--host_platform=@internal_platforms_do_not_use//windows_cross:exec", args)
        self.assertIn(
            "--extra_execution_platforms=@internal_platforms_do_not_use//windows_cross:exec,//bazel/platforms:windows_x86_64_cross",
            args,
        )
        self.assertIn(
            "--repo_env=MONGO_WINDOWS_CROSS_RBE_PLATFORM_IMAGE=docker://example.com/custom@sha256:def",
            args,
        )
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_RBE_PLATFORM_DISTRO=ubuntu24", args)
        self.assertIn("--repo_env=MONGO_WINDOWS_CROSS_RBE_POOL=custom-x64-pool", args)

    def test_platform_specific_options_cannot_override_cross_routing(self):
        args = cross_windows._windows_cross_host_wrapper_action_args(
            ["run", "//target", "--enable_platform_specific_config", "--", "program-arg"],
            {},
            self.containers,
        )
        self.assertLess(
            args.index("--enable_platform_specific_config"),
            args.index("--noenable_platform_specific_config"),
        )
        self.assertLess(args.index("--noenable_platform_specific_config"), args.index("--"))
        self.assertEqual(args[-1], "program-arg")

    def test_config_uses_command_line_image_and_recorded_host_environment(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            config = cross_windows._windows_container_actions_config(
                [
                    f"--output_base={temp_dir}/output",
                    "build",
                    "--repo_env=MONGO_WINDOWS_CROSS_RBE_CONTAINER_IMAGE=docker://example.com/override@sha256:def",
                ],
                {
                    "SYSTEMROOT": "C:/Windows",
                    "PATH": "host-tools",
                    "MONGO_WINDOWS_CROSS_SYSROOT_PATH": "C:/sysroot",
                },
                self.containers,
                pathlib.Path(temp_dir),
            )
        self.assertEqual(config["image"], "example.com/override@sha256:def")
        self.assertEqual(config["runner_environment"]["SYSTEMROOT"], "C:/Windows")
        self.assertEqual(config["host_path"], "host-tools")
        self.assertIn("C:/sysroot", config["mount_paths"])
        self.assertEqual(
            config["sandbox_base"],
            str(cross_windows._linux_action_sandbox_base(pathlib.Path(temp_dir) / "output")),
        )

    def test_failed_preflight_prevents_bazel_invocation(self):
        env = {
            "MONGO_HERMETIC_CONTAINER_GIT_LAYER": "0",
            "MONGO_WINDOWS_CROSS_DEFAULT_CONFIG": "1",
            "MONGO_WINDOWS_CROSS_SYSROOT_URL": "https://example.invalid/sysroot.tar.xz",
            "MONGO_WINDOWS_CROSS_SYSROOT_SHA256": "abc",
        }
        for flags in [
            [],
            ["--config=local"],
            ["--config=windows_unittest", "--config=no-remote-exec"],
        ]:
            with (
                self.subTest(flags=flags),
                mock.patch.object(platform, "system", return_value="Windows"),
                mock.patch.object(
                    cross_windows, "load_remote_execution_containers", return_value=self.containers
                ),
                mock.patch.object(runner, "_write_cross_host_action_config"),
                mock.patch.object(
                    runner,
                    "_prepare_windows_container_actions",
                    side_effect=lambda args, env, resources: (args, 1),
                ),
                mock.patch.object(runner, "_run_direct") as run_direct,
            ):
                rc = runner.run_hermetic_container("bazel", ["build", *flags, "//target"], env)
            self.assertEqual(rc, 1)
            run_direct.assert_not_called()

    def test_preflight_runs_under_shared_publication_lock(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            args = [f"--output_base={temp_dir}/output", "build", "//target"]
            with (
                ExitStack() as resources,
                mock.patch.object(
                    cross_windows, "load_remote_execution_containers", return_value=self.containers
                ),
                mock.patch.object(
                    container_actions, "ensure_container_image", return_value=True
                ) as pull,
                mock.patch.object(
                    cross_windows.windows_action_runner,
                    "prepare_runner_config",
                    side_effect=lambda config: {
                        **config,
                        "docker_command": "selected-linux-docker",
                    },
                ) as select_engine,
                mock.patch.object(
                    cross_windows, "_ensure_windows_action_container", return_value=(True, "")
                ) as preflight,
            ):
                planned, rc = cross_windows._prepare_windows_container_actions(
                    args, {"MONGO_HERMETIC_CONTAINER_GIT_LAYER": "0"}, resources
                )
            config_path = preflight.call_args.args[0]
            config = json.loads(config_path.read_text())
            self.assertEqual(rc, 0)
            self.assertEqual(config["image"], "example.com/image@sha256:abc")
            self.assertEqual(config["docker_command"], "selected-linux-docker")
            select_engine.assert_called_once()
            pull.assert_called_once_with("selected-linux-docker", "example.com/image@sha256:abc")
            self.assertIn("output_base_generation", config)
            self.assertNotIn("compile_input_stage_id", config)
            self.assertFalse(
                any("persistent_container_input_manifest_mnemonic" in arg for arg in planned)
            )
            self.assertIn(f"--output_base={config_path.parent}", planned)
            self.assertTrue(
                (config_path.parent / container_actions.CONTAINER_ACTIONS_LOCK_FILENAME).exists()
            )

    def test_input_manifests_are_only_requested_for_stageable_actions_on_wsl(self):
        for mode in ("", cross_windows.windows_action_runner.engine.WSL_DOCKER_HOST_MODE):
            with (
                self.subTest(mode=mode),
                tempfile.TemporaryDirectory() as temp_dir,
                ExitStack() as resources,
                mock.patch.object(
                    cross_windows, "load_remote_execution_containers", return_value=self.containers
                ),
                mock.patch.object(
                    cross_windows.windows_action_runner,
                    "prepare_runner_config",
                    side_effect=lambda config: {**config, "docker_host_mode": mode},
                ),
                mock.patch.object(container_actions, "ensure_container_image", return_value=True),
                mock.patch.object(
                    cross_windows, "_ensure_windows_action_container", return_value=(True, "")
                ) as preflight,
            ):
                args, rc = cross_windows._prepare_windows_container_actions(
                    [f"--output_base={temp_dir}/output", "build", "//target"],
                    {"MONGO_WINDOWS_CROSS_STAGE_TRACE": "1"},
                    resources,
                )
                prefix = "--experimental_persistent_container_input_manifest_mnemonic="
                flags = [arg for arg in args if arg.startswith(prefix)]
                if mode:
                    self.assertEqual(rc, 0)
                    self.assertEqual(
                        flags,
                        [
                            prefix + name
                            for name in (
                                "CppCompile",
                                "CppArchive",
                                "IdlcGenerator",
                                "WheelInstall",
                                "Rustc",
                                "RustcMetadata",
                                "CargoBuildScriptRun",
                            )
                        ],
                    )
                    config = json.loads(preflight.call_args.args[0].read_text())
                    self.assertRegex(config["compile_input_stage_id"], r"^[0-9a-f]{32}$")
                    self.assertTrue(config["compile_input_stage_trace"])
                else:
                    self.assertEqual(rc, 0)
                    self.assertEqual(flags, [])
                    config = json.loads(preflight.call_args.args[0].read_text())
                    self.assertNotIn("compile_input_stage_id", config)

    def test_staging_config_survives_another_preflight_for_the_same_output_base(self):
        mode = cross_windows.windows_action_runner.engine.WSL_DOCKER_HOST_MODE
        with (
            tempfile.TemporaryDirectory() as temp_dir,
            mock.patch.object(
                cross_windows, "load_remote_execution_containers", return_value=self.containers
            ),
            mock.patch.object(
                cross_windows.windows_action_runner,
                "prepare_runner_config",
                side_effect=lambda config: {**config, "docker_host_mode": mode},
            ),
            mock.patch.object(container_actions, "ensure_container_image", return_value=True),
            mock.patch.object(
                cross_windows, "_ensure_windows_action_container", return_value=(True, "")
            ) as preflight,
            mock.patch.object(runner, "_write_cross_host_action_config"),
            mock.patch.object(runner, "_windows_container_actions_requested", return_value=True),
        ):
            output_base = pathlib.Path(temp_dir) / "output"
            canonical = output_base / container_actions.CONTAINER_ACTIONS_CONFIG_FILENAME
            option = "--experimental_persistent_container_config="
            args = [f"--output_base={output_base}", "build", option + str(canonical), "//target"]

            def run(_bazel, actual_args):
                # The last config option is the one Bazel uses.
                snapshot = pathlib.Path(
                    next(
                        arg[len(option) :]
                        for arg in reversed(actual_args)
                        if arg.startswith(option)
                    )
                )
                self.assertEqual(snapshot, preflight.call_args.args[0])
                self.assertNotEqual(snapshot, canonical)
                config = json.loads(snapshot.read_text(encoding="utf-8"))
                self.assertIn("compile_input_stage_id", config)
                self.assertFalse(config["compile_input_stage_trace"])
                with ExitStack() as resources:
                    _, rc = cross_windows._prepare_windows_container_actions(args, {}, resources)
                    self.assertEqual(rc, 0)
                    other_snapshot = preflight.call_args.args[0]
                    self.assertNotIn(other_snapshot, (canonical, snapshot))
                    self.assertNotIn(
                        "compile_input_stage_id", json.loads(canonical.read_text(encoding="utf-8"))
                    )
                    self.assertEqual(config, json.loads(snapshot.read_text(encoding="utf-8")))
                return 0

            with mock.patch.object(runner, "_run_direct", side_effect=run):
                self.assertEqual(
                    runner._run_windows_cross_host_actions("bazel", args, {}, "Windows"), 0
                )
            self.assertTrue(canonical.is_file())
            self.assertFalse(list(output_base.glob("mongo_windows_compile_staging_*.json")))


if __name__ == "__main__":
    unittest.main()
