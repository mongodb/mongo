"""Unit tests for bazel.wrapper_hook.hermetic_container.config."""

from __future__ import annotations

import dataclasses
import importlib.util
import os
import pathlib
import platform
import subprocess
import tempfile
import unittest
from unittest import mock

from bazel.wrapper_hook.hermetic_container import config as config_module
from bazel.wrapper_hook.hermetic_container import constants, engflow, fsutil, runner, volumes
from bazel.wrapper_hook.hermetic_container import distro as distro_module

HERMETIC_CONTAINER_PATH = (
    pathlib.Path(__file__).parents[2] / "hermetic_container" / "hermetic_container.py"
)
HERMETIC_CONTAINER_SPEC = importlib.util.spec_from_file_location(
    "hermetic_container_under_test", HERMETIC_CONTAINER_PATH
)
assert HERMETIC_CONTAINER_SPEC is not None
hermetic_container = importlib.util.module_from_spec(HERMETIC_CONTAINER_SPEC)
assert HERMETIC_CONTAINER_SPEC.loader is not None
HERMETIC_CONTAINER_SPEC.loader.exec_module(hermetic_container)


class HermeticContainerConfigTest(unittest.TestCase):
    def test_windows_path_converts_to_container_path(self):
        self.assertEqual(
            volumes._container_path(r"C:\work\mongo\.tmp\hermetic_container", "Windows"),
            "/C/work/mongo/.tmp/hermetic_container",
        )

    def test_builds_config_from_selected_container(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-real"
            bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")
            output_root = repo_root / "cache" / "_bazel_user"
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(output_root),
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Linux",
            )

            self.assertEqual(config.distro, "amazon_linux_2023")
            self.assertEqual(config.docker_image.repository, "quay.io/mongodb")
            self.assertEqual(config.bazel_real, str(bazel_real.resolve()))
            self.assertEqual(config.bazel_command, str(bazel_real.resolve()))
            self.assertTrue(output_root.exists())
            self.assertIn("MONGO_BAZEL_IN_HERMETIC_CONTAINER=1", config.env_vars)
            self.assertTrue(any(str(output_root) in volume for volume in config.volumes))

    def test_full_container_passes_image_and_distro_overrides_to_bazel(self):
        containers = {
            "rhel9": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }
        env = {
            "MONGO_HERMETIC_CONTAINER_DISTRO": "rhel9",
            "MONGO_HERMETIC_CONTAINER_IMAGE": "docker://example.com/custom:latest",
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-real"
            bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Linux",
            )

        self.assertIn("MONGO_HERMETIC_CONTAINER_DISTRO=rhel9", config.env_vars)
        self.assertIn(
            "MONGO_HERMETIC_CONTAINER_IMAGE=docker://example.com/custom:latest",
            config.env_vars,
        )

    def test_full_container_mounts_effective_macos_toolchain_overrides(self):
        containers = {"rhel9": {"container-url": "docker://quay.io/mongodb/bazel@sha256:abc123"}}
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            repo_root = root / "repo"
            repo_root.mkdir()
            preferred_llvm, legacy_llvm, rc_sdk, cli_sdk = (
                root / name for name in ("preferred-llvm", "legacy-llvm", "rc-sdk", "cli-sdk")
            )
            for path in (preferred_llvm, legacy_llvm, rc_sdk, cli_sdk):
                path.mkdir()
            (preferred_llvm / "bin").mkdir()
            (preferred_llvm / "bin/clang").touch()
            (preferred_llvm / "lib/clang").mkdir(parents=True)
            for relative in ("usr/lib", "usr/include", "System"):
                (cli_sdk / relative).mkdir(parents=True)
            llvm_alias = root / "llvm-alias"
            llvm_alias.symlink_to(preferred_llvm, target_is_directory=True)
            (repo_root / ".bazelrc").write_text(
                f"build:local-toolchain --repo_env=MONGO_MACOS_CROSS_LLVM_PATH={llvm_alias}\n"
                f"build:local-toolchain --repo_env=MACOS_SDK_PATH={rc_sdk}\n",
                encoding="utf-8",
            )
            bazel_real = repo_root / "bazel-real"
            bazel_real.touch()
            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env={
                    "MONGO_HERMETIC_CONTAINER_DISTRO": "rhel9",
                    "LLVM_PATH": str(legacy_llvm),
                    "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(root / "output"),
                },
                repo_root=repo_root,
                containers=containers,
                system="Linux",
                bazel_args=[
                    "--nohome_rc",
                    "build",
                    "--config=local-toolchain",
                    "--repo_env",
                    f"MACOS_SDK_PATH={cli_sdk}",
                ],
            )
            self.assertIn(f"{preferred_llvm}:{llvm_alias}:ro", config.volumes)
            self.assertIn(f"{cli_sdk}:{cli_sdk}:ro", config.volumes)
            for path in (legacy_llvm, rc_sdk):
                self.assertFalse(any(volume.startswith(f"{path}:") for volume in config.volumes))

    def test_full_container_rejects_non_toolchain_mounts(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir).resolve()
            home = root / "home"
            home.mkdir()
            home_alias = root / "home-alias"
            home_alias.symlink_to(home, target_is_directory=True)
            unrelated = home / "notes"
            unrelated.mkdir()
            regular_file = unrelated / "notes.txt"
            regular_file.touch()
            for path, diagnostic in (
                (home_alias, "cannot mount the host home"),
                (unrelated, "must name a macOS SDK root"),
                (regular_file, "must name an existing absolute directory"),
            ):
                with self.subTest(path=path), self.assertRaisesRegex(ValueError, diagnostic):
                    config_module.build_hermetic_container_config(
                        str(root / "bazel-real"),
                        env={
                            "HOME": str(home),
                            "MONGO_HERMETIC_CONTAINER_DISTRO": "rhel9",
                            "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(root / "cache"),
                        },
                        repo_root=root,
                        containers={
                            "rhel9": {"container-url": "docker://example.com/bazel:latest"}
                        },
                        system="Linux",
                        bazel_args=["build", f"--repo_env=MACOS_SDK_PATH={path}"],
                    )

    def test_linux_full_container_config_accepts_s390x_host_arch(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-real"
            bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")

            with mock.patch.object(platform, "machine", return_value="s390x"):
                config = config_module.build_hermetic_container_config(
                    str(bazel_real),
                    env={"MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023"},
                    repo_root=repo_root,
                    containers=containers,
                    system="Linux",
                )

            self.assertIn("s390x", config.instance_name)

    def test_windows_builds_config_with_container_bazel(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel.exe"
            bazel_real.write_text("", encoding="utf-8")
            output_root = repo_root / "cache" / "_bazel_user"
            llvm_path = repo_root / "llvm"
            llvm_path.mkdir()
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(output_root),
                "MONGO_HERMETIC_CONTAINER_CONTAINER_BAZEL": "/opt/mongodbtoolchain/bazel/bin/bazel",
                "MONGO_WINDOWS_CROSS_LLVM_PATH": str(llvm_path),
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Windows",
            )

            self.assertEqual(config.bazel_command, "/opt/mongodbtoolchain/bazel/bin/bazel")
            self.assertEqual(config.user, "")
            self.assertIn("MONGO_BAZEL_IN_HERMETIC_CONTAINER=1", config.env_vars)
            llvm_container_path = volumes._container_path(llvm_path, "Windows")
            self.assertIn(
                f"MONGO_WINDOWS_CROSS_LLVM_PATH={llvm_container_path}",
                config.env_vars,
            )

    def test_macos_builds_config_with_linux_container_bazel(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir).resolve()
            bazel_real = repo_root / "bazel-darwin"
            bazel_real.write_text("", encoding="utf-8")
            linux_bazel = repo_root / "bazel-linux"
            linux_bazel.write_text("", encoding="utf-8")
            output_root = repo_root / "cache" / "_bazel_user"
            llvm_path = repo_root / "llvm"
            sdk_path = repo_root / "MacOSX15.2.sdk"
            host_sdk = repo_root / "host-sdk"
            (llvm_path / "bin").mkdir(parents=True)
            (llvm_path / "bin/clang").touch()
            (llvm_path / "lib/clang").mkdir(parents=True)
            for relative in ("usr/lib", "usr/include", "System"):
                (sdk_path / relative).mkdir(parents=True)
            host_sdk.mkdir()
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(output_root),
                "MONGO_HERMETIC_CONTAINER_LINUX_BAZEL": str(linux_bazel),
                "LLVM_PATH": str(llvm_path),
                "MACOS_SDK_PATH": str(sdk_path),
                "MACOS_MIN_VERSION": "14.0",
                "SDKROOT": str(host_sdk),
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Darwin",
            )

            self.assertEqual(config.bazel_command, str(linux_bazel))
            self.assertIn(f"{linux_bazel.parent}:{linux_bazel.parent}:ro", config.volumes)
            self.assertIn(f"{llvm_path}:{llvm_path}:ro", config.volumes)
            self.assertIn(f"{sdk_path}:{sdk_path}:ro", config.volumes)
            self.assertIn(f"LLVM_PATH={llvm_path}", config.env_vars)
            self.assertIn(f"MACOS_SDK_PATH={sdk_path}", config.env_vars)
            self.assertIn("MACOS_MIN_VERSION=14.0", config.env_vars)
            self.assertNotIn(f"SDKROOT={host_sdk}", config.env_vars)
            self.assertFalse(any(volume.startswith(f"{host_sdk}:") for volume in config.volumes))
            self.assertEqual(config.docker_image.repository, "mongo-hermetic_container-local")
            self.assertTrue(
                config.docker_image.image_name.startswith("bazel-remote-execution-git:")
            )
            dockerfile = pathlib.Path(config.dockerfile)
            self.assertTrue(dockerfile.is_file())
            dockerfile_text = dockerfile.read_text(encoding="utf-8")
            self.assertIn(
                "FROM quay.io/mongodb/bazel-remote-execution@sha256:abc123",
                dockerfile_text,
            )
            self.assertIn("dnf install -y git", dockerfile_text)
            self.assertIn('rpm -q "$pkg"', dockerfile_text)
            self.assertIn('dnf upgrade -y --releasever=latest "$pkg"', dockerfile_text)
            self.assertIn("python3", dockerfile_text)
            self.assertIn("tar --version", dockerfile_text)

    @unittest.skipIf(os.name == "nt", "runs the generated RUN step with a POSIX shell")
    def test_git_layer_upgrades_each_installed_brotli_package(self):
        for installed in (["brotli"], ["libbrotli"], ["brotli", "libbrotli"], []):
            with self.subTest(installed=installed):
                self.assertEqual(
                    self._git_layer_upgrade_commands(installed),
                    [f"upgrade -y --releasever=latest {package}" for package in installed],
                )

    def test_git_layer_upgrades_brotli_only_on_amazon_linux_2023(self):
        container = {"container-url": "docker://example.com/image@sha256:abc123"}
        containers = {"amazon_linux_2023": container, "rhel9": container}
        for distro, override, expected in (
            ("amazon_linux_2023", None, True),
            ("amazon_linux_2023", "example.com/other@sha256:def456", False),
            ("rhel9", None, False),
        ):
            with self.subTest(distro=distro, override=override):
                with tempfile.TemporaryDirectory() as temp_dir:
                    repo_root = pathlib.Path(temp_dir)
                    bazel_real = repo_root / "bazel-real"
                    bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")
                    env = {
                        "HOME": str(repo_root),
                        "MONGO_HERMETIC_CONTAINER_DISTRO": distro,
                        "MONGO_HERMETIC_CONTAINER_GIT_LAYER": "1",
                        "MONGO_HERMETIC_CONTAINER_LINUX_BAZEL": str(bazel_real),
                    }
                    if override:
                        env["MONGO_HERMETIC_CONTAINER_IMAGE"] = override
                    config = config_module.build_hermetic_container_config(
                        str(bazel_real),
                        env=env,
                        repo_root=repo_root,
                        containers=containers,
                        system="Windows",
                    )
                    dockerfile_text = pathlib.Path(config.dockerfile).read_text(encoding="utf-8")
                self.assertEqual("brotli" in dockerfile_text, expected)

    def _git_layer_upgrade_commands(self, installed: list[str]) -> list[str]:
        """Run the git-layer RUN step against stub commands and return the dnf upgrades."""
        dockerfile = volumes._hermetic_container_git_layer_dockerfile(
            distro_module.parse_docker_image("docker://example.com/image@sha256:abc123"),
            upgrade_brotli=True,
        )
        script = dockerfile.split("\nRUN ", 1)[1]

        with tempfile.TemporaryDirectory() as temp_dir:
            bin_dir = pathlib.Path(temp_dir) / "bin"
            bin_dir.mkdir()
            log = pathlib.Path(temp_dir) / "dnf.log"
            rpm = """shift
for p in "$@"; do
  case " $INSTALLED " in *" $p "*) ;; *) exit 1 ;; esac
done"""
            stubs = {
                "rpm": rpm,
                "dnf": 'echo "$@" >> "$LOG"',
                **dict.fromkeys(("git", "python3", "rm", "tar"), "exit 0"),
            }
            for name, body in stubs.items():
                stub = bin_dir / name
                stub.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8")
                stub.chmod(0o755)

            subprocess.run(
                ["/bin/sh", "-c", script],
                check=True,
                capture_output=True,
                env={
                    "PATH": str(bin_dir),
                    "INSTALLED": " ".join(installed),
                    "LOG": str(log),
                },
            )
            commands = log.read_text(encoding="utf-8").splitlines()
        return [command for command in commands if command.startswith("upgrade")]

    def test_macos_uses_hermetic_container_local_bazel_output_root_by_default(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-darwin"
            bazel_real.write_text("", encoding="utf-8")
            linux_bazel = repo_root / "bazel-linux"
            linux_bazel.write_text("", encoding="utf-8")
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "MONGO_HERMETIC_CONTAINER_LINUX_BAZEL": str(linux_bazel),
                "MONGO_HERMETIC_CONTAINER_DRY_RUN": "1",
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Darwin",
            )

            self.assertEqual(
                config.bazel_user_output_root,
                str(
                    repo_root
                    / ".tmp"
                    / "hermetic_container"
                    / "bazel-output-case-sensitive"
                    / constants.HERMETIC_CONTAINER_OUTPUT_ROOT_VERSION
                    / f"_bazel_{fsutil._current_user()}"
                ),
            )
            self.assertIn(
                f"HOME={repo_root / '.tmp' / 'hermetic_container' / 'home'}",
                config.env_vars,
            )

    def test_macos_case_sensitive_bazel_output_root_can_be_disabled(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            env = {constants.HERMETIC_CONTAINER_MACOS_CASE_SENSITIVE_OUTPUT_ENV: "0"}

            output_root = fsutil._hermetic_container_bazel_user_output_root(
                env,
                repo_root,
                system="Darwin",
            )

            self.assertEqual(
                output_root,
                str(
                    repo_root
                    / ".tmp"
                    / "hermetic_container"
                    / "bazel-output"
                    / constants.HERMETIC_CONTAINER_OUTPUT_ROOT_VERSION
                    / f"_bazel_{fsutil._current_user()}"
                ),
            )

    def test_macos_case_sensitive_output_image_is_created_and_mounted(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)

            with (
                mock.patch.object(
                    fsutil,
                    "_path_is_case_sensitive",
                    side_effect=[False, True],
                ),
                mock.patch.object(fsutil, "_run_host_command") as run_host_command,
            ):
                output_dir = fsutil._macos_case_sensitive_output_dir(repo_root, {})

            image = (
                repo_root
                / ".tmp"
                / "hermetic_container"
                / "bazel-output-case-sensitive.sparsebundle"
            )
            mount_point = repo_root / ".tmp" / "hermetic_container" / "bazel-output-case-sensitive"
            self.assertEqual(output_dir, mount_point)
            self.assertEqual(run_host_command.call_count, 2)
            self.assertEqual(run_host_command.call_args_list[0].args[0][0:2], ["hdiutil", "create"])
            self.assertIn(str(image), run_host_command.call_args_list[0].args[0])
            self.assertEqual(
                run_host_command.call_args_list[1].args[0],
                ["hdiutil", "attach", "-mountpoint", str(mount_point), "-nobrowse", str(image)],
            )

    def test_macos_git_layer_can_be_disabled(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-darwin"
            bazel_real.write_text("", encoding="utf-8")
            linux_bazel = repo_root / "bazel-linux"
            linux_bazel.write_text("", encoding="utf-8")
            output_root = repo_root / "cache" / "_bazel_user"
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(output_root),
                "MONGO_HERMETIC_CONTAINER_LINUX_BAZEL": str(linux_bazel),
                "MONGO_HERMETIC_CONTAINER_GIT_LAYER": "0",
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Darwin",
            )

            self.assertEqual(config.docker_image.repository, "quay.io/mongodb")
            self.assertEqual(
                config.docker_image.image_name,
                "bazel-remote-execution@sha256:abc123",
            )
            self.assertEqual(config.dockerfile, "")

    def test_macos_config_uses_linux_engflow_auth_helper_when_engflow_creds_exist(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            (repo_root / ".bazelrc.engflow_creds").write_text(
                "common --credential_helper=sodalite.cluster.engflow.com=/host/engflow_auth\n",
                encoding="utf-8",
            )
            bazel_real = repo_root / "bazel-darwin"
            bazel_real.write_text("", encoding="utf-8")
            linux_bazel = repo_root / "bazel-linux"
            linux_bazel.write_text("", encoding="utf-8")
            output_root = repo_root / "cache" / "_bazel_user"
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(output_root),
                "MONGO_HERMETIC_CONTAINER_LINUX_BAZEL": str(linux_bazel),
                "MONGO_HERMETIC_CONTAINER_DRY_RUN": "1",
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Darwin",
            )

            self.assertTrue(
                config.credential_helper.endswith(
                    "/.tmp/hermetic_container/engflow_auth/engflow_auth_linux_arm64/engflow_auth"
                )
            )

    def test_sync_engflow_file_token_exports_and_imports_host_token(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            host_helper = repo_root / "engflow_auth"
            host_helper.write_text("", encoding="utf-8")
            (repo_root / ".bazelrc.engflow_creds").write_text(
                f"common --credential_helper=sodalite.cluster.engflow.com={host_helper}\n",
                encoding="utf-8",
            )

            completed_export = subprocess.CompletedProcess(
                args=[],
                returncode=0,
                stdout=b'{"token": "value"}',
                stderr=b"",
            )
            completed_import = subprocess.CompletedProcess(
                args=[],
                returncode=0,
                stdout=b"",
                stderr=b"",
            )
            with (
                mock.patch.object(os, "access", return_value=True),
                mock.patch.object(
                    subprocess,
                    "run",
                    side_effect=[completed_export, completed_import],
                ) as run,
            ):
                macos_token = (
                    repo_root
                    / "home"
                    / "Library"
                    / "Application Support"
                    / "engflow_auth"
                    / "tokens"
                    / "sodalite.cluster.engflow.com"
                )
                macos_token.parent.mkdir(parents=True)
                macos_token.write_text('{"access_token": "value"}', encoding="utf-8")
                engflow._sync_engflow_file_token(repo_root, {}, repo_root / "home")

            self.assertEqual(run.call_count, 2)
            self.assertEqual(
                run.call_args_list[0].args[0],
                [str(host_helper), "export", "sodalite.cluster.engflow.com"],
            )
            self.assertEqual(
                run.call_args_list[1].args[0],
                [str(host_helper), "import", "--store=file"],
            )
            self.assertEqual(run.call_args_list[1].kwargs["input"], b'{"token": "value"}')
            self.assertEqual(run.call_args_list[1].kwargs["env"]["HOME"], str(repo_root / "home"))
            linux_token = (
                repo_root
                / "home"
                / ".config"
                / "engflow_auth"
                / "tokens"
                / "sodalite.cluster.engflow.com"
            )
            self.assertEqual(linux_token.read_text(encoding="utf-8"), '{"access_token": "value"}')

    def test_mounts_host_ca_bundle_for_grpc_roots(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-real"
            bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")
            ca_bundle = repo_root / "ca-certificates.crt"
            ca_bundle.write_text("certs\n", encoding="utf-8")
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(
                    repo_root / "cache" / "_bazel_user"
                ),
                "MONGO_HERMETIC_CONTAINER_CA_BUNDLE": str(ca_bundle),
            }

            config = config_module.build_hermetic_container_config(
                str(bazel_real),
                env=env,
                repo_root=repo_root,
                containers=containers,
                system="Linux",
            )

            container_ca_bundle = constants.DEFAULT_CONTAINER_CA_BUNDLE
            grpc_roots_dir = repo_root / ".tmp" / "hermetic_container" / "grpc_roots"
            self.assertIn(f"{ca_bundle}:{container_ca_bundle}:ro", config.volumes)
            self.assertIn(f"{grpc_roots_dir}:/usr/share/grpc:ro", config.volumes)
            self.assertEqual((grpc_roots_dir / "roots.pem").read_text(encoding="utf-8"), "certs\n")
            self.assertIn(f"SSL_CERT_FILE={container_ca_bundle}", config.env_vars)
            self.assertIn(
                f"GRPC_DEFAULT_SSL_ROOTS_FILE_PATH={container_ca_bundle}",
                config.env_vars,
            )

    def test_builds_config_without_host_home(self):
        containers = {
            "amazon_linux_2023": {
                "container-url": "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
            }
        }

        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir)
            bazel_real = repo_root / "bazel-real"
            bazel_real.write_text("#!/bin/sh\n", encoding="utf-8")
            env = {
                "MONGO_HERMETIC_CONTAINER_DISTRO": "amazon_linux_2023",
                "HERMETIC_CONTAINER_BAZEL_USER_OUTPUT_ROOT": str(
                    repo_root / "cache" / "_bazel_user"
                ),
            }

            with mock.patch.object(pathlib.Path, "home", side_effect=RuntimeError("no home")):
                config = config_module.build_hermetic_container_config(
                    str(bazel_real),
                    env=env,
                    repo_root=repo_root,
                    containers=containers,
                    system="Linux",
                )

            self.assertIn(f"HOME={repo_root / '.tmp' / 'hermetic_container'}", config.env_vars)

    def test_config_fingerprint_changes_with_env_vars(self):
        image = distro_module.parse_docker_image(
            "docker://quay.io/mongodb/bazel-remote-execution@sha256:abc123"
        )
        base = config_module.HermeticContainerConfig(
            distro="amazon_linux_2023",
            docker_image=image,
            instance_name="test",
            bazel_real="/tmp/bazel",
            bazel_command="/tmp/bazel",
            bazel_user_output_root="/tmp/cache",
            hermetic_container_run_file="/tmp/run",
            user="1:1",
            volumes=["/a:/a"],
            env_vars=["A=1"],
            platform="",
            privileged=False,
        )
        changed = dataclasses.replace(base, env_vars=["A=2"])

        self.assertNotEqual(
            config_module._config_fingerprint(base),
            config_module._config_fingerprint(changed),
        )

    def test_injects_cert_env_into_bazel_test_args(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            ca_bundle = pathlib.Path(temp_dir) / "ca-certificates.crt"
            ca_bundle.write_text("certs\n", encoding="utf-8")
            env = {"MONGO_HERMETIC_CONTAINER_CA_BUNDLE": str(ca_bundle)}

            args = runner._bazel_args_with_hermetic_container_env(
                ["test", "//src/..."],
                env,
            )

            container_ca_bundle = constants.DEFAULT_CONTAINER_CA_BUNDLE
            self.assertEqual(args[0], "test")
            self.assertIn(
                f"--action_env=GRPC_DEFAULT_SSL_ROOTS_FILE_PATH={container_ca_bundle}",
                args,
            )
            self.assertIn(
                f"--test_env=GRPC_DEFAULT_SSL_ROOTS_FILE_PATH={container_ca_bundle}",
                args,
            )
            self.assertEqual(args[-1], "//src/...")

    def test_injects_container_repo_path_into_bazel_args(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "//src:mongo"],
            {},
        )

        self.assertIn(
            f"--repo_env=PATH={constants.HERMETIC_CONTAINER_REPOSITORY_PATH}",
            args,
        )

    def test_injects_container_workspace_status_command_into_bazel_args(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "//src:mongo"],
            {},
            workspace_status_command=constants.HERMETIC_CONTAINER_WORKSPACE_STATUS_COMMAND,
        )

        self.assertIn(
            f"--workspace_status_command={constants.HERMETIC_CONTAINER_WORKSPACE_STATUS_COMMAND}",
            args,
        )

    def test_preserves_user_repo_path_override(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "--repo_env=PATH=/custom/bin", "//src:mongo"],
            {},
        )

        self.assertIn("--repo_env=PATH=/custom/bin", args)
        self.assertNotIn(
            f"--repo_env=PATH={constants.HERMETIC_CONTAINER_REPOSITORY_PATH}",
            args,
        )

    def test_preserves_user_workspace_status_command_override(self):
        args = runner._bazel_args_with_hermetic_container_env(
            [
                "build",
                "--workspace_status_command=/custom/python workspace_status.py",
                "//src:mongo",
            ],
            {},
            workspace_status_command=constants.HERMETIC_CONTAINER_WORKSPACE_STATUS_COMMAND,
        )

        self.assertIn("--workspace_status_command=/custom/python workspace_status.py", args)
        self.assertNotIn(
            f"--workspace_status_command={constants.HERMETIC_CONTAINER_WORKSPACE_STATUS_COMMAND}",
            args,
        )

    def test_injects_container_engflow_auth_helper_into_bazel_args(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "//src:mongo"],
            {},
            credential_helper="/tmp/engflow_auth",
        )

        self.assertIn(
            "--credential_helper=sodalite.cluster.engflow.com=/tmp/engflow_auth",
            args,
        )

    def test_preserves_user_credential_helper_override(self):
        args = runner._bazel_args_with_hermetic_container_env(
            [
                "build",
                "--credential_helper=sodalite.cluster.engflow.com=/custom/engflow_auth",
                "//src:mongo",
            ],
            {},
            credential_helper="/tmp/engflow_auth",
        )

        self.assertIn(
            "--credential_helper=sodalite.cluster.engflow.com=/custom/engflow_auth",
            args,
        )
        self.assertNotIn(
            "--credential_helper=sodalite.cluster.engflow.com=/tmp/engflow_auth",
            args,
        )

    def test_windows_cross_config_downloads_top_level_outputs(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "--config=windows-cross-x86_64", "install-dist-test"],
            {},
        )

        self.assertEqual(args[0], "build")
        self.assertIn("--remote_download_outputs=toplevel", args)

    def test_macos_cross_config_downloads_top_level_outputs(self):
        args = runner._bazel_args_with_hermetic_container_env(
            ["build", "--config=macos-cross-arm64", "install-dist-test"],
            {},
        )

        self.assertEqual(args[0], "build")
        self.assertIn("--remote_download_outputs=toplevel", args)

    def test_startup_args_preserved_when_injecting_hermetic_container_env(self):
        args = runner._bazel_args_with_hermetic_container_env(
            [
                "--output_base=/tmp/custom-output-base",
                "build",
                "--config=macos-cross-arm64",
                "install-dist-test",
            ],
            {},
        )

        self.assertEqual(args[0], "--output_base=/tmp/custom-output-base")
        self.assertEqual(args[1], "build")
        self.assertIn("--remote_download_outputs=toplevel", args[2:])

    def test_prepare_wsl_docker_process_env_sets_host_side_hermetic_container_env(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            runner._prepare_hermetic_container_process_env(
                {"MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE": "wsl"}
            )

            self.assertEqual(
                os.environ["HERMETIC_CONTAINER_VOLUME_SOURCE_MODE"],
                "wsl",
            )
            self.assertEqual(
                os.environ["DOCKER_HOST"],
                "tcp://127.0.0.1:2375",
            )
            self.assertEqual(os.environ["DOCKER_API_VERSION"], "1.52")

    def test_prepare_wsl_docker_process_env_respects_docker_host_override(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            runner._prepare_hermetic_container_process_env(
                {
                    "MONGO_HERMETIC_CONTAINER_DOCKER_HOST_MODE": "wsl",
                    "DOCKER_HOST": "tcp://127.0.0.1:2376",
                    "DOCKER_API_VERSION": "1.51",
                }
            )

            self.assertEqual(
                os.environ["DOCKER_HOST"],
                "tcp://127.0.0.1:2376",
            )
            self.assertEqual(os.environ["DOCKER_API_VERSION"], "1.51")


if __name__ == "__main__":
    unittest.main()
