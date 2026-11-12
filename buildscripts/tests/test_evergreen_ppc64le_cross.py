"""Check native PPC test dependencies and ARM64 release build scheduling."""

import shlex
import unittest

from buildscripts.tests import test_evergreen_s390x_cross as cross_tests


class Ppc64leCrossSchedulingTest(cross_tests.S390xCrossSchedulingTest):
    STATIC_VARIANTS = {
        "enterprise-rhel-81-ppc64le": "rhel81-power8-large",
        "enterprise-rhel-9-ppc64le": "rhel9-power-large",
        "enterprise-rhel-10-ppc64le": "rhel10-power-large",
    }
    ARM_DISTROS = {
        "enterprise-rhel-81-ppc64le": "rhel8.8-arm64-r8g-4xlarge",
        "enterprise-rhel-9-ppc64le": "rhel93-arm64-m8g-4xlarge",
        "enterprise-rhel-10-ppc64le": "rhel10.0-arm64-large",
    }
    SMOKE_TASK = "ppc64le_cross_toolchain_smoke"
    CROSS_PACKAGE_GROUP = "compile_all_and_package_serial_no_unittests_TG"
    INTEGRATION_GROUP = "compile_integration_and_test_no_audit_parallel_stream_TG"
    HAS_MONGOR = False
    HAS_CRYPT_PACKAGE = False

    def test_ppc_variants_preserve_native_lld(self) -> None:
        for name in self.STATIC_VARIANTS:
            for variant_name in (name, name + "-dynamic"):
                flags = shlex.split(
                    self.variants[variant_name]["expansions"]["bazel_compile_flags"]
                )
                self.assertEqual(
                    ["--linker=lld"], [flag for flag in flags if flag.startswith("--linker=")]
                )

    def test_shared_archives_use_their_own_variant_paths(self) -> None:
        for name in self.STATIC_VARIANTS:
            dynamic_name = name + "-dynamic"
            self.assertEqual(
                dynamic_name, self.variants[dynamic_name]["expansions"]["compile_variant"]
            )
            self.assertEqual(
                "venv-native",
                self.variants[dynamic_name]["expansions"]["mongo_test_venv_directory"],
            )

    def test_version_recording_waits_for_cross_archive_and_native_venv(self) -> None:
        task = self.tasks["record_ppc64le_server_version"]
        self.assertEqual(
            [{"name": "archive_dist_test"}, {"name": "create_venv"}], task["depends_on"]
        )
        for name, native_host in self.STATIC_VARIANTS.items():
            for variant_name in (name, name + "-dynamic"):
                variant = self.variants[variant_name]
                entry = next(
                    entry
                    for entry in variant["tasks"]
                    if entry["name"] == "record_ppc64le_server_version"
                )
                self.assertTrue(
                    all("arm64" not in host for host in entry.get("distros", variant["run_on"]))
                )
                self.assertEqual(native_host, variant["expansions"]["large_distro_name"])

    def test_native_dbtest_hosts_match_waterfall_release_flags(self) -> None:
        for static_name, native_distro in self.STATIC_VARIANTS.items():
            for variant_name in (static_name, static_name + "-dynamic"):
                variant = self.variants[variant_name]
                entry = next(
                    entry
                    for entry in variant["tasks"]
                    if entry["name"] == "compile_run_and_archive_dbtest_TG"
                )
                for task_name in ("compile_dbtest", "archive_dbtest"):
                    flags = self._release_flags(variant_name, task_name, is_patch=False)
                    expected_distro = (
                        "release-" + native_distro
                        if "--config=public-release" in flags
                        else native_distro
                    )
                    with self.subTest(variant=variant_name, task=task_name):
                        self.assertEqual([expected_distro], entry.get("distros", variant["run_on"]))

    def test_static_variants_exclude_ppc_incompatible_tasks(self) -> None:
        incompatible_tasks = {
            name for name, task in self.tasks.items() if "incompatible_ppc" in task.get("tags", [])
        }
        for variant_name in self.STATIC_VARIANTS:
            selected_tasks = set()
            for entry in self.variants[variant_name]["tasks"]:
                tasks = set(cross_tests._selected_tasks(entry, self.tasks, self.groups))
                selected_tasks.update(tasks)
                with self.subTest(variant=variant_name, selector=entry["name"]):
                    self.assertFalse(tasks & incompatible_tasks, tasks & incompatible_tasks)
            self.assertIn("jsCore", selected_tasks)
            for task_name in ("search", "search_auth", "search_ssl"):
                self.assertIn(task_name, incompatible_tasks)
                self.assertNotIn(task_name, selected_tasks)

    def test_static_smoke_builds_use_test_distros(self) -> None:
        for variant_name, arm_distro in self.ARM_DISTROS.items():
            entry = next(
                entry
                for entry in self.variants[variant_name]["tasks"]
                if entry["name"] == "ppc64le_cross_toolchain_smoke_TG"
            )
            self.assertEqual([arm_distro], entry["distros"])

    def test_selected_tasks_exist_on_v80(self) -> None:
        for variant_name in self.STATIC_VARIANTS:
            for entry in self.variants[variant_name]["tasks"]:
                if not entry["name"].startswith("."):
                    self.assertTrue(
                        entry["name"] in self.tasks or entry["name"] in self.groups,
                        (variant_name, entry["name"]),
                    )


if __name__ == "__main__":
    unittest.main()
