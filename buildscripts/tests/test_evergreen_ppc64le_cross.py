"""Check native PPC test dependencies and ARM64 release build scheduling."""

import shutil
import tempfile
import unittest
from pathlib import Path

from bazel.wrapper_hook import bazelrc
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
    CROSS_PACKAGE_GROUP = "compile_all_and_package_serial_no_unittests_TG"
    REMOTE_LINK_DYNAMIC = False
    INTEGRATION_SUITES = {
        "integration_tests_standalone",
        "integration_tests_replset",
        "integration_tests_replset_ssl_auth",
        "integration_tests_sharded",
    }
    HAS_MONGOR = False

    def test_cross_configs_select_ppc64le_without_architecture_define(self) -> None:
        target_platforms = {
            "enterprise-rhel-81-ppc64le": "rhel8_ppc64le_cross",
            "enterprise-rhel-9-ppc64le": "rhel9_ppc64le_cross",
            "enterprise-rhel-10-ppc64le": "rhel10_ppc64le_cross",
        }
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            shutil.copy(cross_tests.REPO_ROOT / ".bazelrc", root)
            for variant_name, target_platform in target_platforms.items():
                config = self.variants[variant_name]["expansions"]["mongo_ppc64le_cross_config"]
                options = bazelrc._bazel_effective_options(
                    ["--nosystem_rc", "--nohome_rc", "build", f"--config={config}"],
                    env={},
                    repo_root=root,
                )
                architecture_defines = [
                    option for option in options if option.startswith("--define=MONGO_ARCH=")
                ]
                with self.subTest(variant=variant_name):
                    self.assertEqual([], architecture_defines)
                    self.assertIn(f"--platforms=//bazel/platforms:{target_platform}", options)


if __name__ == "__main__":
    unittest.main()
