"""Exercise release distro checks with the real Evergreen compile wrapper."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import yaml

REPO_ROOT = Path(__file__).resolve().parents[1]
WINDOWS = sys.platform in {"win32", "cygwin"}


class BazelCompileTest(unittest.TestCase):
    successful_build_log = "build\n" if WINDOWS else "build\ncapture\n"

    def run_compile(
        self,
        *,
        distro: str | None,
        expected_capture: bool = True,
        expected_release_log: str | None = None,
        expected_reuse: bool = False,
        expected_remote_executor: str | None = None,
        windows: bool = WINDOWS,
        **expansions: str,
    ) -> tuple[subprocess.CompletedProcess, str]:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            src = root / "src"
            evergreen = src / "evergreen"
            evergreen.mkdir(parents=True)
            shutil.copy(REPO_ROOT / "evergreen/bazel_compile.sh", evergreen)
            shutil.copy(REPO_ROOT / "evergreen/bazel_evergreen_shutils.sh", evergreen)
            (src / ".bazelrc").write_text("common:publish --config=public-release-local\n")
            # Keep the real option composition and policy; replace host/server operations.
            (evergreen / "prelude.sh").write_text(
                "activate_venv() { :; }\n"
                "setup_db_contrib_tool() { :; }\n"
                "db-contrib-tool() {\n"
                "  local arg directory\n"
                '  for arg in "$@"; do\n'
                '    case "$arg" in --installDir=*) directory=${arg#--installDir=} ;; esac\n'
                "  done\n"
                '  mkdir -p "$directory"\n'
                '  echo reused > "$directory/dist-test-stripped.tgz"\n'
                "  echo reuse >> build.log\n"
                "}\n"
            )
            with (evergreen / "bazel_evergreen_shutils.sh").open("a") as helpers:
                helpers.write(
                    "\n"
                    "bazel_evergreen_shutils::export_ssl_paths_if_needed() { :; }\n"
                    "bazel_evergreen_shutils::ensure_server_and_print_pid() { :; }\n"
                    "bazel_evergreen_shutils::bazel_get_binary_path() { echo fake-bazel; }\n"
                    "bazel_evergreen_shutils::retry_bazel_cmd() {\n"
                    '  printf "%s\\n" "$*" >> commands.log\n'
                    '  case "$*" in\n'
                    "    *//bazel/config:toolchain_provenance*)\n"
                    "      echo capture >> build.log\n"
                    "      mkdir -p bazel-bin/bazel/config\n"
                    '      echo \'{"compiler_version":"19.1.7"}\' > bazel-bin/bazel/config/toolchain_provenance.json ;;\n'
                    "    *) echo build >> build.log ;;\n"
                    "  esac\n"
                    "}\n"
                    "bazel_evergreen_shutils::write_last_engflow_link() { :; }\n"
                )
            with (evergreen / "bazel_evergreen_shutils.sh").open("a") as helpers:
                helpers.write(
                    "bazel_evergreen_shutils::is_windows() { "
                    + ("true" if windows else "false")
                    + "; }\n"
                )
            expected_capture = expected_capture and not windows
            env = {
                **os.environ,
                "PYTHONPATH": str(REPO_ROOT),
                "python": sys.executable,
                "task_name": "archive_dist_test",
                "project": "mongodb-mongo-master",
                "is_patch": "true",
                "targets": "archive-dist-stripped",
                **expansions,
            }
            env.pop("distro_id", None)
            if distro is not None:
                env["distro_id"] = distro
            result = subprocess.run(
                ["bash", str(evergreen / "bazel_compile.sh")],
                cwd=root,
                env=env,
                text=True,
                capture_output=True,
                check=False,
                timeout=20,
            )
            log = src / "build.log"
            if result.returncode == 0 and expected_reuse:
                self.assertFalse((src / ".bazel_provenance_build_invocation").exists())
                self.assertEqual("reused\n", (src / "bazel-bin/dist-test-stripped.tgz").read_text())
            elif result.returncode == 0:
                invocation_name = (
                    ".bazel_crypt_build_invocation"
                    if env["task_name"] == "crypt_create_lib"
                    else ".bazel_provenance_build_invocation"
                )
                captured_distro = src / f"{invocation_name}.distro_id"
                self.assertEqual(f"{distro}\n", captured_distro.read_text())
                capture_path = src / ".bazel_toolchain_provenance.json"
                self.assertEqual(expected_capture, capture_path.exists())
                if expected_capture:
                    self.assertEqual(
                        {"compiler_version": "19.1.7"}, json.loads(capture_path.read_text())
                    )
                if expected_release_log is not None:
                    invocation = (src / invocation_name).read_text()
                    if expected_release_log:
                        self.assertIn(
                            f"--execution_log_compact_file={expected_release_log}", invocation
                        )
                        self.assertIn("--remote_executor= --noremote_accept_cached", invocation)
                    else:
                        self.assertNotIn("--execution_log_compact_file=", invocation)
                if expected_remote_executor is not None:
                    commands = (src / "commands.log").read_text().splitlines()
                    self.assertEqual(1 if windows else 2, len(commands))
                    for command in commands:
                        self.assertIn(f"--remote_executor={expected_remote_executor}", command)
                        self.assertNotIn("--remote_executor=", command.split())
                        self.assertNotIn("--noremote_accept_cached", command.split())
                        self.assertNotIn("--modify_execution_info=.*=+no-cache", command.split())
            return result, log.read_text() if log.exists() else ""

    def test_provenance_builds_do_not_reuse_another_tasks_binaries(self) -> None:
        for patch, release in (("false", "false"), ("true", "true")):
            for reuse_option in ("build_patch_id", "reuse_compile_from"):
                with self.subTest(patch=patch, release=release, reuse_option=reuse_option):
                    result, log = self.run_compile(
                        distro="release-build-host",
                        expected_release_log=".bazel_release_execution_log.binpb.zst",
                        is_patch=patch,
                        is_release=release,
                        bazel_compile_flags="--config=public-release-local",
                        **{reuse_option: "prior-version"},
                    )
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertEqual(self.successful_build_log, log)

    def test_ordinary_patch_can_still_reuse_a_compile(self) -> None:
        result, log = self.run_compile(
            distro="regular-build-host",
            expected_capture=False,
            expected_reuse=True,
            is_patch="true",
            is_release="false",
            build_patch_id="prior-version",
            compile_variant="producer-variant",
        )
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual("reuse\n", log)

    def test_release_producers_record_execution_logs_across_projects(self) -> None:
        for project in ("mongodb-mongo-master-nightly", "mongodb-mongo-v9.0", "mongo-release"):
            for task, execution_log in (
                ("package", "release_execution_log.binpb.zst"),
                ("crypt_create_lib", "release_execution_log.binpb.zst"),
                ("archive_dist_test", ".bazel_release_execution_log.binpb.zst"),
                (
                    "archive_dist_test_future_git_tag_multiversion",
                    ".bazel_release_execution_log.binpb.zst",
                ),
            ):
                for is_patch in ("true", "false"):
                    with self.subTest(project=project, task=task, patch=is_patch):
                        result, log = self.run_compile(
                            distro="release-build-host",
                            expected_release_log=(
                                ""
                                if project == "mongodb-mongo-master-nightly" and is_patch == "true"
                                else execution_log
                            ),
                            project=project,
                            task_name=task,
                            is_patch=is_patch,
                            is_release="true" if is_patch == "true" else "false",
                            patch_compile_flags="--config=public-release-local",
                        )
                        self.assertEqual(0, result.returncode, result.stderr)
                        self.assertEqual(self.successful_build_log, log)

    def test_nightly_release_patches_preserve_remote_execution(self) -> None:
        for is_release in ("true", "false"):
            for task in ("package", "crypt_create_lib", "archive_dist_test"):
                with self.subTest(is_release=is_release, task=task):
                    result, log = self.run_compile(
                        distro="release-build-host",
                        expected_release_log="",
                        expected_remote_executor="grpcs://remote.example.invalid",
                        project="mongodb-mongo-master-nightly",
                        task_name=task,
                        is_release=is_release,
                        evergreen_remote_exec="on",
                        MONGO_VERSION_OVERRIDE="9.0.0",
                        bazel_args="--remote_executor=grpcs://remote.example.invalid",
                    )
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertEqual(self.successful_build_log, log)

    def test_ordinary_nightly_patch_does_not_require_release_execution_log(self) -> None:
        result, log = self.run_compile(
            distro="regular",
            expected_release_log="",
            project="mongodb-mongo-master-nightly",
            task_name="package",
            is_patch="true",
            is_release="false",
            push_bucket="downloads",
        )
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(self.successful_build_log, log)

    def test_release_profiles_fail_before_build_on_regular_or_missing_distro(self) -> None:
        for profile in ("public-release", "public-release-local", "public-release-rbe", "publish"):
            for flag in (f"--config={profile}", f"--config {profile}"):
                for source in (
                    "bazel_args",
                    "bazel_compile_flags",
                    "task_compile_flags",
                    "patch_compile_flags",
                ):
                    with self.subTest(flag=flag, source=source):
                        result, log = self.run_compile(distro="rhel93-arm64", **{source: flag})
                        self.assertNotEqual(0, result.returncode)
                        self.assertEqual("", log)
                        self.assertIn("Assign the task or task group", result.stderr)
        for distro in (None, ""):
            result, log = self.run_compile(distro=distro, bazel_args="--config=public-release")
            self.assertNotEqual(0, result.returncode)
            self.assertEqual("", log)
            self.assertIn("distro_id='<missing>'", result.stderr)

    def test_all_release_profiles_allow_release_distro(self) -> None:
        for profile in ("public-release", "public-release-local", "public-release-rbe"):
            with self.subTest(profile=profile):
                result, log = self.run_compile(
                    distro="release-rhel93-arm64", bazel_args=f"--config={profile}"
                )
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual(self.successful_build_log, log)

    def test_capture_excludes_windows_hosts(self) -> None:
        for windows in (False, True):
            with self.subTest(windows=windows):
                result, log = self.run_compile(distro="regular", windows=windows)
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual("build\n" if windows else "build\ncapture\n", log)

    def test_analysis_only_flags_use_primary_build_expansion(self) -> None:
        for flags in (
            '--config="compiledb"',
            "--config='compiledb'",
            '--config="$CAPTURE_CONFIG"',
            '--repo_env="no_c++_toolchain=$CAPTURE_NO_CPP"',
        ):
            with self.subTest(flags=flags):
                result, log = self.run_compile(
                    distro="regular",
                    expected_capture=False,
                    bazel_args=flags,
                    CAPTURE_CONFIG="compiledb",
                    CAPTURE_NO_CPP="1",
                )
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual("build\n", log)

    def test_auto_selected_release_profiles_are_checked(self) -> None:
        for expansions in (
            {"MONGO_VERSION_OVERRIDE": "9.0.0"},
            {"is_release": "true", "release_rbe": "true"},
            {"is_release": "true", "is_patch": "false", "push_bucket": "downloads"},
            {"project": "mongodb-mongo-master-nightly", "release_rbe": "true"},
            {
                "project": "mongodb-mongo-master-nightly",
                "is_patch": "false",
                "push_bucket": "downloads",
            },
        ):
            with self.subTest(expansions=expansions):
                result, log = self.run_compile(distro="regular", **expansions)
                self.assertNotEqual(0, result.returncode)
                self.assertEqual("", log)

    def test_master_builds_do_not_auto_select_release_profiles(self) -> None:
        for is_patch in ("true", "false"):
            for release_rbe in ("true", "false"):
                with self.subTest(patch=is_patch, release_rbe=release_rbe):
                    result, log = self.run_compile(
                        distro="regular",
                        is_patch=is_patch,
                        release_rbe=release_rbe,
                        push_bucket="downloads",
                    )
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertEqual(self.successful_build_log, log)

    def test_explicit_release_on_master_still_requires_release_distro(self) -> None:
        for distro in ("regular", "release-build-host"):
            with self.subTest(distro=distro):
                result, log = self.run_compile(distro=distro, MONGO_VERSION_OVERRIDE="9.0.0")
                self.assertEqual(
                    distro.startswith("release-"), result.returncode == 0, result.stderr
                )
                self.assertEqual(
                    self.successful_build_log if distro.startswith("release-") else "", log
                )

    def test_release_projects_still_select_release_profiles(self) -> None:
        for project in ("mongodb-mongo-v8.0", "mongo-release", "mongodb-mongo-master-nightly"):
            for release_rbe in ("true", "false"):
                with self.subTest(project=project, release_rbe=release_rbe):
                    result, log = self.run_compile(
                        distro="regular",
                        project=project,
                        is_patch="false",
                        release_rbe=release_rbe,
                        push_bucket="downloads",
                    )
                    self.assertNotEqual(0, result.returncode)
                    self.assertEqual("", log)
                    self.assertIn("Assign the task or task group", result.stderr)

    def test_non_release_build_allows_regular_distro(self) -> None:
        result, log = self.run_compile(distro="regular", bazel_args="--config=evg --release=True")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(self.successful_build_log, log)

    def test_cross_build_uses_executing_distro(self) -> None:
        flags = "--config=linux-s390x-rhel9-cross-rbe-arm64 --config=public-release-local"
        for distro in ("rhel93-arm64-m8g-4xlarge", "release-rhel93-arm64-m8g-4xlarge"):
            with self.subTest(distro=distro):
                result, log = self.run_compile(distro=distro, bazel_compile_flags=flags)
                self.assertEqual(
                    distro.startswith("release-"), result.returncode == 0, result.stderr
                )
                self.assertEqual(
                    self.successful_build_log if distro.startswith("release-") else "", log
                )

    def test_ibm_release_variant_assignments_in_patch_and_waterfall(self) -> None:
        config = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/variants/ibm/test_release.yml").read_text()
        )
        for variant in config["buildvariants"]:
            if not variant["expansions"]["has_packages"]:
                continue
            build_entries = [
                task
                for task in variant["tasks"]
                if task["name"].startswith(
                    (
                        "compile_all_and_package_",
                        "compile_and_archive_dist_test_",
                        "compile_test_and_package_",
                        "compile_test_serial_",
                    )
                )
                or task["name"] == "crypt_create_lib"
            ]
            self.assertTrue(build_entries, variant["name"])
            for entry in build_entries:
                for is_patch in ("true", "false"):
                    with self.subTest(variant=variant["name"], task=entry["name"], patch=is_patch):
                        result, log = self.run_compile(
                            distro=entry["distros"][0],
                            project="mongodb-mongo-master-nightly",
                            bazel_compile_flags=variant["expansions"]["bazel_compile_flags"],
                            push_bucket=variant["expansions"]["push_bucket"],
                            release_rbe=str(variant["expansions"]["release_rbe"]).lower(),
                            is_patch=is_patch,
                        )
                        self.assertEqual(0, result.returncode, result.stderr)
                        self.assertEqual(self.successful_build_log, log)

    def test_macos_development_variant_builds_and_tests_packages_on_arm64_mac(self) -> None:
        config = yaml.safe_load(
            (
                REPO_ROOT
                / "etc/evergreen_yml_components/variants/macos/test_dev_master_branch_only.yml"
            ).read_text()
        )
        variant = next(v for v in config["buildvariants"] if v["name"] == "enterprise-macos-arm64")
        self.assertEqual(variant["run_on"], ["macos-15-arm64"])
        self.assertEqual(variant["expansions"]["macos_package_test_arch"], "arm64")
        self.assertEqual(variant["expansions"]["macos_package_test_edition"], "Enterprise")
        # The macOS cross configs run local actions in a Linux container, and the
        # Evergreen macOS hosts have no container runtime (BF-47908).
        flags = variant["expansions"].get("bazel_compile_flags", "").split()
        self.assertFalse(
            {"--config=macos-cross-arm64", "--config=no-remote-exec"} & set(flags), flags
        )
        names = {task["name"] for task in variant["tasks"]}
        self.assertTrue({"compile_test_and_package_serial_TG", "test_packages_macos_TG"} <= names)
        self.assertNotIn("compile_test_serial_TG", names)

    def test_ibm_builds_arm64_archives_before_running_native_tests(self) -> None:
        variants = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/variants/ibm/test_release.yml").read_text()
        )["buildvariants"]
        for variant in variants:
            with self.subTest(variant=variant["name"]):
                tasks = {task["name"]: task for task in variant["tasks"]}

                def dependencies(task_name: str) -> set[str]:
                    return {dep["name"] for dep in tasks[task_name]["depends_on"]}

                is_ppc = "ppc64le" in variant["name"]
                if variant["expansions"]["has_packages"]:
                    builds = ["cross_archive_release_tests_TG", "crypt_create_lib"]
                    integration = (
                        "run_ibm_integration_tests_no_audit_TG"
                        if is_ppc
                        else "run_ibm_integration_tests_TG"
                    )
                    runners = {
                        integration: "cross_archive_integration_tests",
                        "cross_dbtest": "cross_archive_dbtest",
                        "cross_crypt_run_tests": "cross_archive_crypt_tests",
                        "cross_stitch_support_run_tests": "cross_archive_stitch_support_tests",
                    }
                    self.assertTrue(tasks["crypt_create_lib"]["distros"][0].startswith("release-"))
                    self.assertEqual(
                        "--symbols-only", variant["expansions"]["crypt_run_tests_flags"]
                    )
                    for task_name in ("crypt_lib_package", "crypt_push"):
                        self.assertIn("cross_crypt_run_tests", dependencies(task_name))
                    self.assertIn("crypt_lib_package", dependencies("test_crypt_packages"))
                    self.assertEqual(
                        {"test_crypt_packages", "jsCore"},
                        dependencies("save_waterfall_artifacts_crypt_shared"),
                    )
                    for task_name in ("push", "publish_packages"):
                        self.assertIn("cross_dbtest", dependencies(task_name))
                else:
                    builds = ["cross_archive_dbtest_TG", "cross_archive_unittests_TG"]
                    runners = {
                        "cross_dbtest": "cross_archive_dbtest",
                        ".ibm_cross_unit_test_group": "cross_archive_unittests",
                    }
                    self.assertEqual(
                        "unittests_second_group" if is_ppc else None,
                        variant["expansions"].get("ibm_cross_unit_group2_suite"),
                    )
                for name in builds:
                    self.assertIn("arm64", tasks[name]["distros"][0])
                for name, archive in runners.items():
                    self.assertIn("power" if is_ppc else "zseries", tasks[name]["distros"][0])
                    self.assertIn(archive, dependencies(name))

    def test_development_libraries_do_not_select_release_profiles(self) -> None:
        config = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/tasks/compile_tasks.yml").read_text()
        )
        tasks = {task["name"]: task for task in config["tasks"]}
        variants = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/variants/ibm/test_release.yml").read_text()
        )["buildvariants"]
        for name in ("compile_mongor", "stitch_support_create_lib"):
            task = tasks[name]
            compile_vars = next(
                c["vars"] for c in task["commands"] if c.get("func") == "bazel compile"
            )
            for release_rbe in ("true", "false"):
                for is_patch in ("true", "false"):
                    with self.subTest(task=name, release_rbe=release_rbe, patch=is_patch):
                        result, log = self.run_compile(
                            distro="regular",
                            project="mongodb-mongo-master-nightly",
                            push_bucket="downloads",
                            release_rbe=release_rbe,
                            is_patch=is_patch,
                            **{
                                key: str(value).lower() if isinstance(value, bool) else str(value)
                                for key, value in compile_vars.items()
                            },
                        )
                        self.assertEqual(0, result.returncode, result.stderr)
                        self.assertEqual(self.successful_build_log, log)
                        self.assertNotIn("Release configuration(s)", result.stderr)
            for variant in variants:
                for entry in variant["tasks"]:
                    if entry["name"] == name:
                        self.assertFalse(
                            entry["distros"][0].startswith("release-"), variant["name"]
                        )

    def test_ibm_test_only_variants_in_patch_and_waterfall(self) -> None:
        config = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/variants/ibm/test_release.yml").read_text()
        )
        variants = [v for v in config["buildvariants"] if not v["expansions"]["has_packages"]]
        self.assertEqual(6, len(variants))
        for variant in variants:
            expansions = variant["expansions"]
            for entry in variant["tasks"]:
                distro = entry["distros"][0]
                with self.subTest(variant=variant["name"], task=entry["name"]):
                    self.assertFalse(distro.startswith("release-"))
                    for project in ("mongodb-mongo-master-nightly", "mongodb-mongo-v8.0"):
                        for is_patch in ("true", "false"):
                            result, log = self.run_compile(
                                distro=distro,
                                project=project,
                                bazel_compile_flags=expansions["bazel_compile_flags"],
                                push_bucket=expansions["push_bucket"],
                                release_rbe=str(expansions["release_rbe"]).lower(),
                                is_patch=is_patch,
                            )
                            self.assertEqual(0, result.returncode, result.stderr)
                            self.assertEqual(self.successful_build_log, log)
                            self.assertNotIn("Release configuration(s)", result.stderr)

                    # Test-only variant settings must not bypass explicit release checks.
                    for release_flags in (
                        {"MONGO_VERSION_OVERRIDE": "9.0.0"},
                        {"bazel_args": "--config=public-release"},
                    ):
                        result, log = self.run_compile(
                            distro=distro,
                            project="mongodb-mongo-master-nightly",
                            bazel_compile_flags=expansions["bazel_compile_flags"],
                            push_bucket=expansions["push_bucket"],
                            release_rbe=str(expansions["release_rbe"]).lower(),
                            is_patch="false",
                            **release_flags,
                        )
                        self.assertNotEqual(0, result.returncode)
                        self.assertEqual("", log)
                        self.assertIn("Assign the task or task group", result.stderr)


if __name__ == "__main__":
    unittest.main()
