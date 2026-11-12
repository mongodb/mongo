"""Keep ARM64 compilation and native s390x test execution separate."""

import unittest
from pathlib import Path

import yaml


class EvergreenS390xCrossTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[2]
        cls.config = yaml.safe_load(
            (root / "etc/evergreen_yml_components/definitions.yml").read_text())
        cls.variants = yaml.safe_load(
            (root / "etc/evergreen_yml_components/variants/ibm.yml").read_text())["buildvariants"]
        cls.tasks = {task["name"]: task for task in cls.config["tasks"]}
        cls.groups = {group["name"]: group for group in cls.config["task_groups"]}

    def test_compile_group_never_executes_target_binaries(self):
        group = self.groups["compile_s390x_cross_and_package_TG"]
        self.assertEqual(group["tasks"][0], "s390x_cross_configuration_tests")
        self.assertIn("package", group["tasks"])
        self.assertIn("archive_dist_test_debug", group["tasks"])
        self.assertIn("archive_s390x_test_binaries", group["tasks"])
        self.assertNotIn("run_dbtest", group["tasks"])
        self.assertFalse(any(task.startswith("integration_tests_") for task in group["tasks"]))
        self.assertEqual(group["setup_task"][0]["params"]["updates"][0],
                         {"key": "s390x_cross_compile", "value": "true"})
        self.assertTrue(
            all(
                isinstance(update["value"], str)
                for update in group["setup_task"][0]["params"]["updates"]))

    def test_release_variants_use_matching_arm64_hosts(self):
        for variant in self.variants:
            if "s390x" not in variant["name"]:
                continue
            with self.subTest(variant=variant["name"]):
                tasks = {task["name"]: task for task in variant["tasks"]}
                cross = tasks["compile_s390x_cross_and_package_TG"]
                distro = variant["expansions"]["s390x_cross_distro"]
                self.assertEqual(cross["distros"], [
                    "release-rhel8.8-arm64-r8g-4xlarge"
                    if distro == "rhel8" else "release-rhel90-arm64-large"
                ])
                self.assertIn({"name": "archive_s390x_native_venv"}, cross["depends_on"])
                for dependency in self.tasks["compile_dist_test"]["depends_on"]:
                    self.assertIn(dependency, cross["depends_on"])
                self.assertTrue(all("zseries" in host for host in variant["run_on"]))
                self.assertNotIn("s390x_cross_compile", variant["expansions"])
                self.assertIn("--linker=gold", variant["expansions"]["compile_flags"])
                native = tasks["run_s390x_native_tests_TG"]
                self.assertIn({"name": "archive_s390x_test_binaries"}, native["depends_on"])

    def test_native_group_preserves_original_runtime_tasks(self):
        group = self.groups["run_s390x_native_tests_TG"]
        original = self.groups["small_compile_test_and_package_serial_no_unittests_TG"]
        expected = [
            task for task in original["tasks"]
            if task.startswith("integration_tests_") or task == "run_dbtest"
        ]
        self.assertEqual(group["tasks"], expected)
        setup = group["setup_group"]
        self.assertLess(
            setup.index({"func": "set task expansion macros"}), setup.index({"func": "do setup"}))
        self.assertFalse(
            any(command.get("func") == "scons compile" for command in group["setup_group"]))

    def test_archive_contains_binaries_and_selector(self):
        archive = self.tasks["archive_s390x_test_binaries"]["commands"][0]["params"]
        self.assertIn("./build/install/bin/**", archive["include"])
        self.assertIn("./build/integration_tests.txt", archive["include"])
        self.assertEqual(archive["source_dir"], "src")

    def test_python_archives_have_distinct_producers(self):
        native = self.tasks["archive_s390x_native_venv"]
        self.assertEqual(native["commands"][-1]["params"]["remote_file"], "${mongo_venv}")
        uploads = self.tasks["archive_dist_test"]["commands"]
        host_upload = next(
            command for command in uploads if command.get("command") == "s3.put"
            and command["params"].get("local_file") == "venv.tgz")
        self.assertEqual(host_upload["params"]["remote_file"],
                         "${mongo_venv}${s390x_cross_venv_suffix|}")
        self.assertEqual(native["depends_on"], [])

    def test_version_recording_waits_for_target_binaries(self):
        task = self.tasks["record_s390x_server_version"]
        self.assertIn({"name": "archive_dist_test"}, task["depends_on"])
        self.assertIn({"name": "archive_s390x_native_venv"}, task["depends_on"])
        self.assertIn("./dist-test/bin/mongod", task["commands"][1]["params"]["args"])


if __name__ == "__main__":
    unittest.main()
