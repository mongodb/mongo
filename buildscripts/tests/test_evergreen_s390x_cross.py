"""Regression tests for native test scheduling on s390x cross-build variants."""

import os
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path
from typing import Any

import yaml

from bazel.wrapper_hook.bazelrc import _bazel_effective_options

COMPONENT_ROOT = Path(__file__).absolute().parents[2] / "etc" / "evergreen_yml_components"
REPO_ROOT = COMPONENT_ROOT.parents[1]
STATIC_VARIANTS = {
    "enterprise-rhel-83-s390x": "rhel83-zseries-large",
    "enterprise-rhel-9-s390x": "rhel9-zseries-large",
    "enterprise-rhel-10-s390x": "rhel10-zseries-large",
}
ARM_DISTROS = {
    "enterprise-rhel-83-s390x": "rhel8.8-arm64-r8g-4xlarge",
    "enterprise-rhel-9-s390x": "rhel93-arm64-m8g-4xlarge",
    "enterprise-rhel-10-s390x": "rhel10.0-arm64-large",
}


def _load_component(path: Path) -> dict[str, Any]:
    return yaml.safe_load(path.read_text(encoding="utf-8"))


def _selected_tasks(
    entry: dict[str, Any], tasks: dict[str, Any], groups: dict[str, Any]
) -> list[str]:
    """Expand task groups and the tag/name intersections used by these variants."""
    selector = entry["name"]
    if selector in groups:
        return groups[selector]["tasks"]
    if selector in tasks:
        return [selector]

    def matches(name: str, task: dict[str, Any]) -> bool:
        tags = task.get("tags", [])
        for term in selector.split():
            negated = term.startswith("!")
            term = term.removeprefix("!")
            present = term[1:] in tags if term.startswith(".") else term == name
            if present == negated:
                return False
        return True

    return [name for name, task in tasks.items() if matches(name, task)]


def _dependencies(dependencies: list[str | dict[str, Any]]) -> list[dict[str, Any]]:
    return [
        {"name": dependency} if isinstance(dependency, str) else dependency
        for dependency in dependencies
    ]


class S390xCrossSchedulingTest(unittest.TestCase):
    STATIC_VARIANTS = STATIC_VARIANTS
    ARM_DISTROS = ARM_DISTROS
    CROSS_PACKAGE_GROUP = "compile_all_and_package_serial_no_unittests_TG"
    REMOTE_LINK_DYNAMIC = True
    INTEGRATION_SUITES = {
        "integration_tests_standalone",
        "integration_tests_standalone_audit",
        "integration_tests_standalone_grpc",
        "integration_tests_replset",
        "integration_tests_replset_ssl_auth",
        "integration_tests_sharded",
    }
    HAS_MONGOR = False

    def test_cross_tasks_use_allowed_team_tags(self) -> None:
        lint_config = _load_component(REPO_ROOT / "etc/evergreen_lint.yml")
        tag_groups = next(
            rule["tag_groups"]
            for rule in lint_config["rules"]
            if rule["rule"] == "enforce-tags-for-tasks"
        )
        allowed_tags = next(
            group["tag_list"]
            for group in tag_groups
            if group["group_name"] == "team_assignment_tags"
        )
        for name, task in self.tasks.items():
            if name.startswith("cross_"):
                team_tags = [
                    tag for tag in task["tags"] if tag.startswith("assigned_to_jira_team_")
                ]
                with self.subTest(task=name):
                    self.assertEqual(1, len(team_tags))
                    self.assertIn(team_tags[0], allowed_tags)

    def test_selected_tasks_exist_on_v83(self) -> None:
        for static_name in self.STATIC_VARIANTS:
            for variant_name in (static_name, static_name + "-dynamic"):
                for entry in self.variants[variant_name]["tasks"]:
                    if not entry["name"].startswith("."):
                        self.assertTrue(
                            entry["name"] in self.tasks or entry["name"] in self.groups,
                            (variant_name, entry["name"]),
                        )

    @classmethod
    def setUpClass(cls) -> None:
        cls.tasks: dict[str, Any] = {}
        cls.groups: dict[str, Any] = {}
        for path in (COMPONENT_ROOT / "tasks").rglob("*.yml"):
            component = _load_component(path)
            cls.tasks.update({task["name"]: task for task in component.get("tasks", [])})
            cls.groups.update({group["name"]: group for group in component.get("task_groups", [])})
        cls.variants = {
            variant["name"]: variant
            for variant in _load_component(
                COMPONENT_ROOT / "variants/ibm/test_release_master_and_lts_branches_only.yml"
            )["buildvariants"]
        }
        cls.functions = _load_component(COMPONENT_ROOT / "definitions.yml")["functions"]

    def _fetches_venv(self, commands: list[dict[str, Any]]) -> bool:
        for command in commands:
            if command.get("display_name") == "fetch venv":
                return True
            if function_name := command.get("func"):
                function = self.functions.get(function_name, [])
                function_commands = [function] if isinstance(function, dict) else function
                if self._fetches_venv(function_commands):
                    return True
        return False

    def _release_flags(self, variant_name: str, task_name: str, *, is_patch: bool) -> list[str]:
        compile_command = next(
            command
            for command in self.tasks[task_name]["commands"]
            if command.get("func") in ("bazel compile", "bazel test")
        )
        expansions = self.variants[variant_name]["expansions"] | compile_command.get("vars", {})
        env = os.environ.copy()
        for key in (
            "MONGO_VERSION_OVERRIDE",
            "release_rbe",
            "push_bucket",
            "compiling_for_test",
            "release_binary_only",
        ):
            env.pop(key, None)
        env.update(
            {
                key: str(value).lower() if isinstance(value, bool) else str(value)
                for key, value in expansions.items()
            }
        )
        env["is_patch"] = str(is_patch).lower()
        result = subprocess.run(
            [
                "bash",
                "-c",
                'source "$1"; bazel_evergreen_shutils::maybe_release_flag "--config=evg"',
                "release-flags-test",
                str(REPO_ROOT / "evergreen/bazel_evergreen_shutils.sh"),
            ],
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        return shlex.split(result.stdout)

    def test_critical_selectors_preserve_task_dependencies(self) -> None:
        for variant_name in self.STATIC_VARIANTS:
            variant = self.variants[variant_name]
            all_selected_tasks = set()
            for entry in variant["tasks"]:
                if not entry["name"].startswith((".development_critical", ".all_variants")):
                    continue
                selected_tasks = _selected_tasks(entry, self.tasks, self.groups)
                all_selected_tasks.update(selected_tasks)
                for task_name in selected_tasks:
                    task = self.tasks[task_name]
                    effective = _dependencies(entry.get("depends_on", task.get("depends_on", [])))
                    with self.subTest(variant=variant_name, task=task_name):
                        for dependency in _dependencies(task.get("depends_on", [])):
                            self.assertIn(dependency, effective)
                        self.assertIn({"name": "create_venv"}, effective)
            self.assertTrue(all_selected_tasks, variant_name)

    def test_all_native_venv_consumers_wait_for_the_native_producer(self) -> None:
        for variant_name in self.STATIC_VARIANTS:
            variant = self.variants[variant_name]
            checked_consumers = set()
            for entry in variant["tasks"]:
                for task_name in _selected_tasks(entry, self.tasks, self.groups):
                    task = self.tasks[task_name]
                    if not self._fetches_venv(task.get("commands", [])):
                        continue
                    checked_consumers.add(task_name)
                    effective = _dependencies(entry.get("depends_on", task.get("depends_on", [])))
                    with self.subTest(variant=variant_name, task=task_name):
                        self.assertIn({"name": "create_venv"}, effective)
            self.assertIn("unittest_shell_hang_analyzer_gen", checked_consumers)
            self.assertIn("generate_buildid_to_debug_symbols_mapping", checked_consumers)

    def test_hang_analyzer_preserves_dependencies_and_waits_for_native_venv(self) -> None:
        task_name = "unittest_shell_hang_analyzer_gen"
        task = self.tasks[task_name]
        for variant_name in self.STATIC_VARIANTS:
            entry = next(
                entry
                for entry in self.variants[variant_name]["tasks"]
                if entry["name"] == task_name
            )
            effective = _dependencies(entry.get("depends_on", task["depends_on"]))
            with self.subTest(variant=variant_name):
                for dependency in _dependencies(task["depends_on"]):
                    self.assertIn(dependency, effective)
                self.assertIn({"name": "create_venv"}, effective)

    def test_all_cross_builds_run_on_arm64(self) -> None:
        for variant_name, variant in self.variants.items():
            if variant_name.removesuffix("-dynamic") not in self.STATIC_VARIANTS:
                continue
            for entry in variant["tasks"]:
                for task_name in _selected_tasks(entry, self.tasks, self.groups):
                    task = self.tasks[task_name]
                    if any(
                        c.get("func") in ("bazel compile", "bazel test") for c in task["commands"]
                    ):
                        with self.subTest(variant=variant_name, task=task_name):
                            self.assertIn("arm64", entry.get("distros", variant["run_on"])[0])

    def test_native_test_coverage_and_artifact_dependencies(self) -> None:
        integration_suites = self.INTEGRATION_SUITES
        for static_name, native_distro in self.STATIC_VARIANTS.items():
            for variant_name in (static_name, static_name + "-dynamic"):
                variant = self.variants[variant_name]
                scheduled = {
                    name: entry.get("distros", variant["run_on"])
                    for entry in variant["tasks"]
                    for name in _selected_tasks(entry, self.tasks, self.groups)
                }
                native_suites = set()
                for name, distros in scheduled.items():
                    if not name.startswith("cross_") or name.startswith("cross_archive_"):
                        continue
                    task = self.tasks[name]
                    fetch = next(
                        (
                            c
                            for c in task["commands"]
                            if c.get("func") == "fetch cross test archive"
                        ),
                        None,
                    )
                    if fetch is None:
                        continue
                    with self.subTest(variant=variant_name, task=name):
                        self.assertEqual([native_distro], distros)
                        self.assertIn({"name": "create_venv"}, task["depends_on"])
                        producers = [
                            self.tasks[d["name"]]
                            for d in task["depends_on"]
                            if d["name"].startswith("cross_archive_")
                        ]
                        self.assertEqual(1, len(producers))
                        producer = producers[0]
                        self.assertIn(producer["name"], scheduled)
                        uploads = [
                            c
                            for c in producer["commands"]
                            if c.get("func") == "upload cross test archive"
                        ]
                        self.assertIn(
                            fetch["vars"]["test_archive"],
                            [upload["vars"]["test_archive"] for upload in uploads],
                        )
                        compile_vars = next(
                            c["vars"]
                            for c in producer["commands"]
                            if c.get("func") == "bazel compile"
                        )
                        self.assertIn(
                            "archive-" + fetch["vars"]["test_archive"],
                            shlex.split(compile_vars["targets"]),
                        )
                        for command in task["commands"]:
                            if command.get("func") == "run tests":
                                suite = command["vars"]["suite"]
                                native_suites.add(suite)
                self.assertIn("dbtest", native_suites)
                if variant_name == static_name:
                    self.assertEqual(
                        integration_suites,
                        {
                            suite
                            for suite in native_suites
                            if suite.startswith("integration_tests_")
                        },
                    )
                    self.assertIn("cross_stitch_support_run_tests", scheduled)
                else:
                    self.assertEqual(
                        8, len([suite for suite in native_suites if suite.startswith("unittests_")])
                    )
                    self.assertIn(
                        "unittests_cross_second_group",
                        native_suites,
                    )

    def test_standalone_bazel_check_cross_compiles(self) -> None:
        variants = _load_component(
            COMPONENT_ROOT / "variants/amazon/test_dev_master_branch_only.yml"
        )["buildvariants"]
        variant = next(v for v in variants if v["name"] == "rhel83-s390x-bazel-compile")
        self.assertIn("arm64", variant["run_on"][0])
        self.assertEqual(
            "linux-s390x-rhel8-cross-gcc-arm64", variant["expansions"]["mongo_s390x_cross_config"]
        )
        self.assertIn("--compiler_type=gcc", variant["expansions"]["bazel_compile_flags"])
        self.assertEqual("on", variant["expansions"]["evergreen_remote_exec"])

    def test_cross_build_variants_enable_rbe(self) -> None:
        for variant_name, variant in self.variants.items():
            if variant_name.removesuffix("-dynamic") in self.STATIC_VARIANTS:
                with self.subTest(variant=variant_name):
                    self.assertEqual("on", variant["expansions"]["evergreen_remote_exec"])
                    self.assertFalse(variant["expansions"]["release_rbe"])

    def test_cross_publication_waits_for_native_dbtest(self) -> None:
        for variant_name in self.STATIC_VARIANTS:
            variant = self.variants[variant_name]
            for task_name in ("push", "publish_packages"):
                entry = next(e for e in variant["tasks"] if e["name"] == task_name)
                with self.subTest(variant=variant_name, task=task_name):
                    defaults = _dependencies(self.tasks[task_name]["depends_on"])
                    expected = [
                        {**dependency, "name": "cross_dbtest"}
                        if dependency["name"] == "run_dbtest"
                        else dependency
                        for dependency in defaults
                    ]
                    self.assertEqual(expected, _dependencies(entry["depends_on"]))

    def test_generated_cross_flags_enable_rbe_and_preserve_release_execution(self) -> None:
        for variant_name in (
            name for name in self.variants if name.removesuffix("-dynamic") in self.STATIC_VARIANTS
        ):
            with self.subTest(variant=variant_name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                src = root / "src"
                scripts = src / "evergreen"
                scripts.mkdir(parents=True)
                (scripts / "prelude.sh").write_text("")
                generator = scripts / "generate_evergreen_bazelrc.sh"
                shutil.copy(REPO_ROOT / "evergreen/generate_evergreen_bazelrc.sh", generator)
                # Isolate the real workspace configs from developer credentials and overrides.
                (src / ".bazelrc").write_text(
                    "\n".join(
                        line
                        for line in (REPO_ROOT / ".bazelrc").read_text().splitlines()
                        if not line.startswith("try-import ")
                    )
                    + "\ntry-import %workspace%/.bazelrc.evergreen\n"
                )
                bin_dir = root / "bin"
                bin_dir.mkdir()
                for command, output in (("uname", "aarch64"), ("git", "test-revision")):
                    executable = bin_dir / command
                    executable.write_text(f"#!/bin/sh\necho {output}\n", newline="\n")
                    executable.chmod(0o755)
                env = {
                    **os.environ,
                    "PATH": str(bin_dir) + os.pathsep + os.environ["PATH"],
                    "TMPDIR": str(root / "tmp"),
                    "requester": "patch",
                    "bazelrc_flags": "",
                    "mongo_ppc64le_cross_config": "",
                    "mongo_s390x_cross_config": "",
                    **{
                        key: str(value).lower() if isinstance(value, bool) else str(value)
                        for key, value in self.variants[variant_name]["expansions"].items()
                    },
                    **{
                        key: "test"
                        for key in (
                            "task_id",
                            "execution",
                            "build_variant",
                            "task_name",
                            "project",
                            "version_id",
                            "otel_trace_id",
                            "distro_id",
                            "build_id",
                        )
                    },
                }
                subprocess.run(
                    ["bash", str(generator)], cwd=root, env=env, capture_output=True, check=True
                )
                for release_flags in ([], ["--config=public-release-local"]):
                    options = _bazel_effective_options(
                        [
                            "--nosystem_rc",
                            "--nohome_rc",
                            "build",
                            "--config=evg",
                            *release_flags,
                            *shlex.split(env["bazel_compile_flags"]),
                        ],
                        env={},
                        repo_root=src,
                    )
                    if "-rhel-9-" in variant_name:
                        host_platform = [o for o in options if o.startswith("--host_platform=")][-1]
                        execution_platforms = [
                            o for o in options if o.startswith("--extra_execution_platforms=")
                        ][-1]
                        self.assertEqual(
                            "--host_platform=//bazel/platforms:rhel9_arm64", host_platform
                        )
                        self.assertEqual(
                            "--extra_execution_platforms=//bazel/platforms:rhel9_arm64,"
                            "//bazel/platforms:rhel9_arm64_cross",
                            execution_platforms,
                        )
                    executor = [o for o in options if o.startswith("--remote_executor=")][-1]
                    cache = [o for o in options if o.startswith("--remote_cache=")][-1]
                    self.assertEqual("--remote_cache=grpcs://sodalite.cluster.engflow.com", cache)
                    if release_flags:
                        self.assertEqual("--remote_executor=", executor)
                        self.assertIn("--modify_execution_info=.*=+no-cache", options)
                    else:
                        self.assertEqual(
                            "--remote_executor=grpcs://sodalite.cluster.engflow.com", executor
                        )
                        self.assertNotIn("--modify_execution_info=.*=+no-cache", options)
                        self.assertNotIn("--modify_execution_info=.*=+no-remote-exec", options)
                    self.assertIn("--//bazel/config:remote_link=True", options)
                    local_link = (
                        variant_name in self.STATIC_VARIANTS or not self.REMOTE_LINK_DYNAMIC
                    )
                    for mnemonic in (
                        "CppLink",
                        "CppArchive",
                        "SolibSymlink",
                        "ExtractDebugInfo",
                        "StripDebugInfo",
                    ):
                        strategy = [o for o in options if o.startswith(f"--strategy={mnemonic}=")][
                            -1
                        ]
                        expected_strategy = "local" if local_link else "remote,local"
                        self.assertEqual(f"--strategy={mnemonic}={expected_strategy}", strategy)
                        cache_rules = [
                            o
                            for o in options
                            if o.startswith("--modify_execution_info=")
                            and mnemonic in o
                            and o.endswith(("=+no-remote-cache", "=-no-remote-cache"))
                        ]
                        self.assertTrue(cache_rules)
                        self.assertEqual(local_link, cache_rules[-1].endswith("=+no-remote-cache"))
                    self.assertEqual(
                        "--strategy=TestRunner=local",
                        [o for o in options if o.startswith("--strategy=TestRunner=")][-1],
                    )

    def test_archive_extraction_preserves_installed_paths_and_permissions(self) -> None:
        commands = self.functions["fetch cross test archive"]
        self.assertNotIn("optional", commands[0]["params"])
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "dist-test"
            (source / "bin").mkdir(parents=True)
            binary = source / "bin/test_binary"
            binary.write_text("test binary")
            binary.chmod(0o755)
            (source / "install-mongo_unittest_first_group_test_list.txt").write_text(
                "bazel-bin/install/bin/test_binary"
            )
            (root / "src").mkdir()
            with tarfile.open(root / "src/cross-test-binaries.tgz", "w:gz") as archive:
                archive.add(source, arcname="dist-test")
            subprocess.run(["bash", "-c", commands[1]["params"]["script"]], cwd=root, check=True)
            installed = root / "src/bazel-bin/install"
            self.assertTrue(os.access(installed / "bin/test_binary", os.X_OK))
            self.assertEqual(
                "bazel-bin/install/bin/test_binary",
                (installed / "install-mongo_unittest_first_group_test_list.txt").read_text(),
            )

    def test_unit_test_archives_share_one_cross_build(self) -> None:
        producer = self.tasks["cross_archive_unittests"]
        compile_commands = [
            command for command in producer["commands"] if command.get("func") == "bazel compile"
        ]
        self.assertEqual(1, len(compile_commands))
        self.assertEqual(compile_commands[0], producer["commands"][0])
        compile_vars = compile_commands[0]["vars"]
        self.assertTrue(compile_vars["compiling_for_test"])
        self.assertIn("--include_autogenerated_targets=True", compile_vars["bazel_args"])
        self.assertIn("--separate_debug=False", compile_vars["bazel_args"])
        self.assertEqual("${unittest_compile_flags}", compile_vars["task_compile_flags"])
        archives = []
        for group in range(1, 9):
            consumer = self.tasks[f"cross_unit_test_group{group}"]
            fetch = next(
                command
                for command in consumer["commands"]
                if command.get("func") == "fetch cross test archive"
            )
            archives.append(fetch["vars"]["test_archive"])
            self.assertIn({"name": producer["name"]}, consumer["depends_on"])
        self.assertEqual(8, len(set(archives)))
        self.assertCountEqual(
            ["archive-" + archive for archive in archives], shlex.split(compile_vars["targets"])
        )
        uploads = producer["commands"][1:]
        self.assertTrue(
            all(command.get("func") == "upload cross test archive" for command in uploads)
        )
        self.assertCountEqual(archives, [command["vars"]["test_archive"] for command in uploads])
        task_group = self.groups["cross_archive_unittests_TG"]
        self.assertEqual([producer["name"]], task_group["tasks"])
        self.assertEqual(1, task_group["max_hosts"])
        for static_name, arm_distro in self.ARM_DISTROS.items():
            variant = self.variants[static_name + "-dynamic"]
            entry = next(entry for entry in variant["tasks"] if entry["name"] == task_group["name"])
            self.assertEqual([arm_distro], entry["distros"])

    def test_native_unittest_tasks_configure_runfiles(self) -> None:
        for group in range(1, 9):
            task = self.tasks[f"cross_unit_test_group{group}"]
            run_tests = next(
                command for command in task["commands"] if command.get("func") == "run tests"
            )
            with self.subTest(group=group):
                self.assertEqual(
                    "bazel-bin/install/runfiles", run_tests["vars"]["test_runfiles_dir"]
                )

    def test_explicit_native_compile_tasks_use_large_hosts(self) -> None:
        task_names = {
            "crypt_create_lib",
            "crypt_lib_package",
            "stitch_support_create_lib",
            "cross_stitch_support_run_tests",
        }
        if self.HAS_MONGOR:
            task_names.add("compile_mongor")
        for variant_name, large_distro in self.STATIC_VARIANTS.items():
            variant = self.variants[variant_name]
            for task_name in task_names:
                entry = next(entry for entry in variant["tasks"] if entry["name"] == task_name)
                with self.subTest(variant=variant_name, task=task_name):
                    build_distro = (
                        self.ARM_DISTROS[variant_name]
                        if task_name
                        in {
                            "compile_mongor",
                            "crypt_create_lib",
                            "crypt_lib_package",
                            "stitch_support_create_lib",
                        }
                        else large_distro
                    )
                    expected_distro = (
                        "release-" + build_distro
                        if task_name == "crypt_create_lib"
                        else build_distro
                    )
                    self.assertEqual([expected_distro], entry.get("distros", variant["run_on"]))

    def test_crypt_release_artifacts_are_validated_on_native_hosts(self) -> None:
        consumer = self.tasks["cross_crypt_run_tests"]
        producer = self.tasks["cross_archive_crypt_tests"]
        for task in (consumer, producer):
            for command in task["commands"]:
                if function_name := command.get("func"):
                    self.assertTrue(function_name in self.functions, function_name)
        self.assertIn({"name": "crypt_create_lib"}, consumer["depends_on"])
        self.assertIn({"name": producer["name"]}, consumer["depends_on"])
        self.assertFalse(any(c.get("func") == "bazel compile" for c in consumer["commands"]))
        fetch = next(c for c in consumer["commands"] if c.get("command") == "s3.get")
        release_upload = next(
            c
            for c in self.tasks["crypt_create_lib"]["commands"]
            if c.get("command") == "s3.put"
            and c["params"].get("display_name") == "Mongo crypt Library"
        )
        self.assertEqual(release_upload["params"]["remote_file"], fetch["params"]["remote_file"])
        compile_vars = next(
            c["vars"] for c in producer["commands"] if c.get("func") == "bazel compile"
        )
        self.assertTrue(compile_vars["compiling_for_test"])
        self.assertIn("--config=evg_crypt_test", compile_vars["bazel_args"])
        run = next(c for c in consumer["commands"] if c.get("type") == "test")
        self.assertIn("--require-unittests", run["params"]["args"])
        for variant_name, native_distro in self.STATIC_VARIANTS.items():
            variant = self.variants[variant_name]
            entries = {entry["name"]: entry for entry in variant["tasks"]}
            with self.subTest(variant=variant_name):
                self.assertEqual("--symbols-only", variant["expansions"]["crypt_run_tests_flags"])
                self.assertEqual([native_distro], entries[consumer["name"]]["distros"])
                self.assertEqual(
                    [self.ARM_DISTROS[variant_name]], entries[producer["name"]]["distros"]
                )
                for task_name in ("crypt_push", "save_waterfall_artifacts_crypt_shared"):
                    self.assertIn({"name": consumer["name"]}, entries[task_name]["depends_on"])

    def test_static_variants_retain_native_integration_coverage(self) -> None:
        expected = {"cross_" + suite for suite in self.INTEGRATION_SUITES}
        for variant_name, large_distro in self.STATIC_VARIANTS.items():
            variant = self.variants[variant_name]
            scheduled = {
                task_name: entry.get("distros", variant["run_on"])
                for entry in variant["tasks"]
                for task_name in _selected_tasks(entry, self.tasks, self.groups)
            }
            for task_name in expected:
                with self.subTest(variant=variant_name, task=task_name):
                    self.assertEqual([large_distro], scheduled.get(task_name))

    def test_only_distributable_cross_builds_use_release_distros(self) -> None:
        for static_name, arm_distro in self.ARM_DISTROS.items():
            static_variant = self.variants[static_name]
            dynamic_variant = self.variants[static_name + "-dynamic"]
            with self.subTest(variant=dynamic_variant["name"]):
                self.assertFalse(dynamic_variant["expansions"].get("compiling_for_test", False))
                self.assertTrue(dynamic_variant["expansions"].get("release_binary_only"))
                self.assertFalse(dynamic_variant["expansions"].get("release_rbe"))
                entry = next(
                    entry
                    for entry in dynamic_variant["tasks"]
                    if entry["name"] == "compile_and_archive_dist_test_TG"
                )
                self.assertEqual([arm_distro], entry["distros"])
            with self.subTest(variant=static_name):
                self.assertFalse(static_variant["expansions"].get("compiling_for_test", False))
                entry = next(
                    entry
                    for entry in static_variant["tasks"]
                    if entry["name"] == self.CROSS_PACKAGE_GROUP
                )
                self.assertEqual(["release-" + arm_distro], entry["distros"])

    def test_dynamic_server_builds_preserve_release_binary_flags_on_waterfall(self) -> None:
        for static_name in self.STATIC_VARIANTS:
            for task_name in (
                "archive_dist_test",
                "archive_dist_test_debug",
            ):
                with self.subTest(variant=static_name, task=task_name):
                    self.assertEqual(
                        ["--config=evg", "--config=public-release-local"],
                        self._release_flags(static_name, task_name, is_patch=False),
                    )
                    self.assertEqual(
                        ["--config=evg", "--config=release-binary"],
                        self._release_flags(static_name + "-dynamic", task_name, is_patch=False),
                    )
                    self.assertEqual(
                        ["--config=evg"],
                        self._release_flags(static_name + "-dynamic", task_name, is_patch=True),
                    )

    def test_test_only_tasks_do_not_gain_release_binary_flags(self) -> None:
        for static_name in self.STATIC_VARIANTS:
            for variant_name in (static_name, static_name + "-dynamic"):
                for task_name in (
                    "cross_archive_integration_tests",
                    "cross_archive_stitch_support_tests",
                    "cross_archive_crypt_tests",
                    "cross_archive_unittests",
                ):
                    with self.subTest(variant=variant_name, task=task_name):
                        self.assertEqual(
                            ["--config=evg"],
                            self._release_flags(variant_name, task_name, is_patch=False),
                        )

    def test_cross_dbtest_preserves_waterfall_binary_settings(self) -> None:
        for static_name in self.STATIC_VARIANTS:
            for variant_name in (static_name, static_name + "-dynamic"):
                with self.subTest(variant=variant_name):
                    self.assertEqual(
                        ["--config=evg", "--config=release-binary"],
                        self._release_flags(variant_name, "cross_archive_dbtest", is_patch=False),
                    )
                    self.assertEqual(
                        ["--config=evg"],
                        self._release_flags(variant_name, "cross_archive_dbtest", is_patch=True),
                    )

    def test_release_binary_config_shares_public_release_binary_settings(self) -> None:
        configs: dict[str, list[str]] = {}
        for line in (REPO_ROOT / ".bazelrc").read_text(encoding="utf-8").splitlines():
            if line.startswith("common:"):
                config, *flags = shlex.split(line)
                configs.setdefault(config.removeprefix("common:"), []).extend(flags)
        self.assertEqual(
            {
                "--//bazel/config:release=True",
                "--//bazel/config:extensions_signature_verification_secure=True",
                "--stamp",
            },
            set(configs["release-binary"]),
        )
        self.assertIn("--config=release-binary", configs["public-release"])


if __name__ == "__main__":
    unittest.main()
