"""End-to-end tests for buildscripts/bazel_burn_in.py."""

import ast
import json
import os
import platform
import re
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import call, patch

import yaml


def _is_nightly_project() -> bool:
    """Return True if running under the mongodb-mongo-master-nightly Evergreen project."""

    # The nightly project runs against etc/evergreen_nightly.yml, which (unlike release branches)
    # has the test_dev variants commented out, so it defines no variant with the resmoke_tests
    # burn-in task. Burn-in task generation therefore produces nothing there and the burn-in-task
    # end-to-end test cannot assert on it.
    NIGHTLY_PROJECT_NAME = "mongodb-mongo-master-nightly"
    try:
        with open("../expansions.yml", encoding="utf8") as f:
            expansions = yaml.safe_load(f) or {}
    except FileNotFoundError:
        # No expansions (e.g. local runs) means this is not the nightly project.
        return False
    return expansions.get("project") == NIGHTLY_PROJECT_NAME


BAZEL_NO_REMOTE_EXEC_CONFIG = "--config=no-remote-exec"
# Query only the resmoke suites subtree instead of all targets to keep this
# end-to-end test's runtime reasonable.
RESMOKE_CONFIG_SCOPE = "//jstests/suites/..."
RESMOKE_CONFIG_QUERY = f"kind(resmoke_config, {RESMOKE_CONFIG_SCOPE})"
MAX_BAZEL_COMMAND_RETRIES = 3
INITIAL_BAZEL_COMMAND_RETRY_DELAY_SECONDS = 1


def _bazel_build_command() -> list[str]:
    return [
        "bazel",
        "build",
        BAZEL_NO_REMOTE_EXEC_CONFIG,
        "--build_tag_filters=resmoke_config",
        RESMOKE_CONFIG_SCOPE,
    ]


def _bazel_query_command() -> list[str]:
    return [
        "bazel",
        "query",
        BAZEL_NO_REMOTE_EXEC_CONFIG,
        RESMOKE_CONFIG_QUERY,
    ]


def _resmoke_config_output_path(label: str) -> str:
    """Return the path of the config file produced by the given resmoke_config target.

    The rule declares its output as `<target name minus the _config suffix>.yml` in the
    target's own package (see `_resmoke_config_impl` in bazel/resmoke/resmoke.bzl), so the
    path is fully determined by the label. Deriving it lets us use `bazel query`, which only
    needs the loading phase, instead of `bazel cquery`, which builds a second
    configured-target graph and costs more than the build it follows.
    """
    package, name = label.removeprefix("@@").removeprefix("//").split(":")
    return os.path.join("bazel-bin", package, name.removesuffix("_config") + ".yml")


def _resmoke_suite_configs(query_stdout: str) -> str:
    """Build the label -> config path mapping from `bazel query` output."""
    lines = []
    for label in query_stdout.split():
        path = _resmoke_config_output_path(label)
        # Targets that are incompatible with this platform build no config file. They have
        # no mapping to emit, and burn-in cannot run them anyway.
        if os.path.exists(path):
            lines.append(f"{label}: {path}")
    return "\n".join(lines) + "\n"


def _run_bazel_command_with_backoff(
    command: list[str], description: str
) -> subprocess.CompletedProcess[str]:
    for attempt in range(MAX_BAZEL_COMMAND_RETRIES + 1):
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode == 0:
            return result

        if attempt == MAX_BAZEL_COMMAND_RETRIES:
            return result

        backoff_seconds = INITIAL_BAZEL_COMMAND_RETRY_DELAY_SECONDS * (2**attempt)
        print(
            f"Bazel {description} failed with exit code "
            f"{result.returncode} (attempt {attempt + 1}/{MAX_BAZEL_COMMAND_RETRIES + 1}); "
            f"retrying in {backoff_seconds}s..."
        )
        time.sleep(backoff_seconds)

    raise AssertionError("unreachable")


def _run_bazel_build_with_backoff() -> subprocess.CompletedProcess[str]:
    return _run_bazel_command_with_backoff(_bazel_build_command(), "build")


def _run_bazel_query_with_backoff() -> subprocess.CompletedProcess[str]:
    return _run_bazel_command_with_backoff(_bazel_query_command(), "query")


@unittest.skipUnless(
    platform.system() == "Linux" and platform.machine().lower() not in {"ppc64le", "s390x"},
    "Burn-in task generation only runs on x86/arm Linux",
)
class TestBazelBurnInEnd2End(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        print("\nBuilding resmoke configs with bazel...")
        build_result = _run_bazel_build_with_backoff()
        if build_result.returncode != 0:
            raise RuntimeError(
                "Failed to build resmoke configs with bazel after "
                f"{MAX_BAZEL_COMMAND_RETRIES + 1} attempts:\n"
                f"stdout: {build_result.stdout}\n"
                f"stderr: {build_result.stderr}"
            )

        print("Generating resmoke_suite_configs.yml...")
        query_result = _run_bazel_query_with_backoff()

        if query_result.returncode != 0:
            raise RuntimeError(
                "Failed to query resmoke configs with bazel after "
                f"{MAX_BAZEL_COMMAND_RETRIES + 1} attempts:\n"
                f"stdout: {query_result.stdout}\n"
                f"stderr: {query_result.stderr}"
            )

        with open("resmoke_suite_configs.yml", "w") as f:
            f.write(_resmoke_suite_configs(query_result.stdout))

    @classmethod
    def tearDownClass(cls):
        """Clean up resmoke_suite_configs.yml file after tests complete."""
        if os.path.exists("resmoke_suite_configs.yml"):
            os.remove("resmoke_suite_configs.yml")

    @unittest.skipIf(
        _is_nightly_project(),
        "The nightly project's Evergreen config has no burn-in variants, so no tasks are generated",
    )
    def test_generate_tasks(self):
        mock_changed_files = "jstests/core/js/jssymbol.js"

        with tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False) as f:
            outfile = f.name

        try:
            print("Generating tasks...")
            process = subprocess.run(
                [
                    sys.executable,
                    "buildscripts/bazel_burn_in.py",
                    "generate-tasks",
                    "abc",  # Is effectively ignored since --test-changed-files is used
                    "--outfile",
                    outfile,
                    "--test-changed-files",
                    mock_changed_files,
                ],
                text=True,
                capture_output=True,
            )

            self.assertEqual(
                0,
                process.returncode,
                f"bazel_burn_in.py generate-tasks failed with stderr: {process.stderr}",
            )

            self.assertTrue(os.path.exists(outfile), "Output file should be created")

            with open(outfile, "r") as f:
                try:
                    output_json = json.load(f)
                    self.assertIsNotNone(output_json, "Output should be valid JSON")

                    self.assertIn(
                        "buildvariants", output_json, "JSON should contain 'buildvariants'"
                    )
                    self.assertIn("tasks", output_json, "JSON should contain 'tasks'")

                    buildvariants = output_json["buildvariants"]
                    tasks = output_json["tasks"]

                    self.assertIsInstance(buildvariants, list, "buildvariants should be a list")
                    self.assertIsInstance(tasks, list, "tasks should be a list")

                    # Property 1: tasks exist for the changed test (jssymbol.js)
                    found_burn_in_for_test = False
                    for task in tasks:
                        if "burn_in" in task["name"]:
                            commands = task.get("commands", [])
                            for cmd in commands:
                                if cmd.get("func") == "execute resmoke tests via bazel":
                                    targets = cmd.get("vars", {}).get("targets", "")
                                    if "jssymbol.js" in targets and "burn_in" in targets:
                                        found_burn_in_for_test = True
                                        break
                        if found_burn_in_for_test:
                            break

                    self.assertTrue(
                        found_burn_in_for_test,
                        "Should have burn-in tasks for the changed test file (jssymbol.js)",
                    )

                    # Property 2: no duplicate tasks
                    task_names = [task["name"] for task in tasks]
                    unique_task_names = set(task_names)
                    self.assertEqual(
                        len(task_names),
                        len(unique_task_names),
                        f"Found duplicate task names: {[name for name in task_names if task_names.count(name) > 1]}",
                    )

                    # Property 3: no duplicate build variants
                    variant_names = [variant["name"] for variant in buildvariants]
                    unique_variant_names = set(variant_names)
                    self.assertEqual(
                        len(variant_names),
                        len(unique_variant_names),
                        f"Found duplicate variant names: {[name for name in variant_names if variant_names.count(name) > 1]}",
                    )

                except json.JSONDecodeError as e:
                    self.fail(f"Output file does not contain valid JSON: {e}")

        finally:
            if os.path.exists(outfile):
                os.remove(outfile)

    def test_generate_targets(self):
        import buildscripts.bazel_burn_in as under_test

        mock_changed_files = "jstests/core/js/jssymbol.js"

        # Snapshot BUILD.bazel files that generate-targets will modify so we
        # can restore them afterward without clobbering unrelated user changes.
        targets = under_test.query_targets_to_burn_in("abc", mock_changed_files)
        affected_files = set()
        for target in targets:
            build_file, _ = under_test.parse_bazel_target(target.original_target)
            affected_files.add(build_file)

        originals = {}
        for path in affected_files:
            if os.path.exists(path):
                with open(path, "r") as f:
                    originals[path] = f.read()

        try:
            print("Running generate-targets...")
            result = subprocess.run(
                [
                    sys.executable,
                    "buildscripts/bazel_burn_in.py",
                    "generate-targets",
                    "abc",
                    "--test-changed-files",
                    mock_changed_files,
                ],
                text=True,
                capture_output=True,
            )

            self.assertEqual(
                0,
                result.returncode,
                f"generate-targets failed with stderr: {result.stderr}",
            )
        finally:
            # Restore only the files we touched.
            for path, content in originals.items():
                with open(path, "w") as f:
                    f.write(content)


class TestListComprehensionRuleParser(unittest.TestCase):
    """Validates that _read_rule_from_list_comprehension can parse every list-comprehension
    resmoke_suite_test target defined in jstests/suites/ or buildscripts/modules/atlas/suites/.

    Any new suite added with a format the parser cannot handle will cause this test to fail,
    surfacing the problem before burn-in breaks in CI.  No Bazel invocation is needed.
    """

    def _find_list_comprehension_targets(self) -> dict[str, dict[str, str]]:
        """Return each BUILD file's mapping from suite names to multiversion strings."""
        import glob

        results: dict[str, dict[str, str]] = {}
        build_files = glob.glob("jstests/suites/**/BUILD.bazel", recursive=True) + glob.glob(
            "buildscripts/modules/atlas/suites/**/BUILD.bazel", recursive=True
        )
        for build_file in build_files:
            with open(build_file) as f:
                content = f.read()
            targets = {}
            for m in re.finditer(
                r"for\s+suite_name\s*,\s*\w+\s+in\s*(\{[^}]+\})\.items\s*\(\)",
                content,
            ):
                targets.update(ast.literal_eval(m.group(1)))
            if targets:
                results[os.path.normpath(build_file)] = targets
        return results

    def test_all_targets_parseable(self):
        import buildscripts.bazel_burn_in as under_test

        all_targets = self._find_list_comprehension_targets()
        self.assertTrue(all_targets, "No list-comprehension targets found; check glob path")
        atlas_build = os.path.normpath("buildscripts/modules/atlas/suites/BUILD.bazel")
        if os.path.isfile(atlas_build):
            self.assertIn(atlas_build, all_targets, "No Atlas suite targets discovered")

        for build_file, targets in all_targets.items():
            for name, version in targets.items():
                with self.subTest(build_file=build_file, name=name):
                    rule = under_test._read_rule_from_list_comprehension(build_file, name)
                    self.assertIsNotNone(
                        rule,
                        f"_read_rule_from_list_comprehension returned None for '{name}' in {build_file}",
                    )
                    self.assertIn(
                        f'"{name}"',
                        rule,
                        f"Instantiated rule for '{name}' does not contain the expected name",
                    )
                    self.assertIn(f'matrix_suites/generated_suites/{name}.yml"', rule)
                    self.assertIn(f'"//bazel/resmoke/multiversion:{version}"', rule)


class TestBazelCommandConfiguration(unittest.TestCase):
    def assert_uses_bazelrc_raapi_without_remote_execution(self, command):
        self.assertIn(BAZEL_NO_REMOTE_EXEC_CONFIG, command)
        self.assertNotIn("--config=local", command)

    def test_build_uses_bazelrc_raapi_without_remote_execution(self):
        self.assert_uses_bazelrc_raapi_without_remote_execution(_bazel_build_command())

    def test_query_uses_bazelrc_raapi_without_remote_execution(self):
        self.assert_uses_bazelrc_raapi_without_remote_execution(_bazel_query_command())


class TestResmokeSuiteConfigs(unittest.TestCase):
    def test_output_path_derived_from_label(self):
        self.assertEqual(
            os.path.join("bazel-bin", "jstests/suites", "core.yml"),
            _resmoke_config_output_path("//jstests/suites:core_config"),
        )

    def test_output_path_strips_repository_prefix(self):
        self.assertEqual(
            _resmoke_config_output_path("//jstests/suites:core_config"),
            _resmoke_config_output_path("@@//jstests/suites:core_config"),
        )

    def test_configs_map_labels_to_existing_paths(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            os.makedirs(os.path.join(tmpdir, "bazel-bin", "jstests", "suites"))
            with open(os.path.join(tmpdir, "bazel-bin", "jstests", "suites", "core.yml"), "w"):
                pass

            cwd = os.getcwd()
            os.chdir(tmpdir)
            try:
                configs = _resmoke_suite_configs(
                    "//jstests/suites:core_config\n//jstests/suites:incompatible_config\n"
                )
            finally:
                os.chdir(cwd)

        # The incompatible target builds no config file and is filtered out.
        self.assertEqual(
            {
                "//jstests/suites:core_config": os.path.join(
                    "bazel-bin", "jstests/suites", "core.yml"
                )
            },
            yaml.safe_load(configs),
        )


class TestRunBazelCommandWithBackoff(unittest.TestCase):
    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.time.sleep")
    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.subprocess.run")
    def test_build_retries_until_success(self, run_mock, sleep_mock):
        run_mock.side_effect = [
            subprocess.CompletedProcess(
                args=["bazel"], returncode=1, stdout="", stderr="failed once"
            ),
            subprocess.CompletedProcess(
                args=["bazel"], returncode=1, stdout="", stderr="failed twice"
            ),
            subprocess.CompletedProcess(args=["bazel"], returncode=0, stdout="success", stderr=""),
        ]

        result = _run_bazel_build_with_backoff()
        expected_backoffs = [
            call(INITIAL_BAZEL_COMMAND_RETRY_DELAY_SECONDS * (2**attempt)) for attempt in range(2)
        ]

        self.assertEqual(0, result.returncode)
        self.assertEqual(3, run_mock.call_count)
        self.assertEqual(2, sleep_mock.call_count)
        sleep_mock.assert_has_calls(expected_backoffs)

    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.time.sleep")
    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.subprocess.run")
    def test_query_retries_until_success(self, run_mock, sleep_mock):
        run_mock.side_effect = [
            subprocess.CompletedProcess(args=["bazel"], returncode=1, stdout="", stderr="failed"),
            subprocess.CompletedProcess(args=["bazel"], returncode=0, stdout="success", stderr=""),
        ]

        result = _run_bazel_query_with_backoff()

        self.assertEqual(0, result.returncode)
        self.assertEqual(2, run_mock.call_count)
        sleep_mock.assert_called_once_with(INITIAL_BAZEL_COMMAND_RETRY_DELAY_SECONDS)

    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.time.sleep")
    @patch("buildscripts.tests.burn_in.test_bazel_burn_in_end2end.subprocess.run")
    def test_returns_last_failure_after_max_retries(self, run_mock, sleep_mock):
        failures = [
            subprocess.CompletedProcess(
                args=["bazel"], returncode=1, stdout="", stderr=f"failed {idx}"
            )
            for idx in range(MAX_BAZEL_COMMAND_RETRIES + 1)
        ]
        run_mock.side_effect = failures

        result = _run_bazel_build_with_backoff()
        expected_backoffs = [
            call(INITIAL_BAZEL_COMMAND_RETRY_DELAY_SECONDS * (2**attempt))
            for attempt in range(MAX_BAZEL_COMMAND_RETRIES)
        ]

        self.assertEqual(1, result.returncode)
        self.assertEqual(MAX_BAZEL_COMMAND_RETRIES + 1, run_mock.call_count)
        self.assertEqual(MAX_BAZEL_COMMAND_RETRIES, sleep_mock.call_count)
        sleep_mock.assert_has_calls(expected_backoffs)


if __name__ == "__main__":
    unittest.main()
