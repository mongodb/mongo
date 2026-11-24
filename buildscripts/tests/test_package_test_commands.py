import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

from buildscripts.package_test import package_test_commands as under_test


class PackageTestCommandsTest(unittest.TestCase):
    def test_python_setup_validates_native_python_without_symlinking(self) -> None:
        commands = under_test.build_python_setup_commands("python3")

        self.assertEqual(1, len(commands))
        self.assertIn("python3 --version", commands[0])
        self.assertIn("Required Python interpreter python3 is unavailable", commands[0])
        self.assertNotIn("ln -s", commands[0])

    def test_python_setup_validates_scl_python_before_symlinking(self) -> None:
        python_command = "/opt/rh/rh-python38/root/usr/bin/python3"
        commands = under_test.build_python_setup_commands(python_command)

        self.assertEqual(2, len(commands))
        self.assertIn(f"{python_command} --version", commands[0])
        self.assertIn("Required Python interpreter", commands[0])
        self.assertEqual(f"ln -s {python_command} /usr/bin/python3", commands[1])

    def test_apt_setup_configures_retries_for_all_apt_processes(self) -> None:
        (config_command,) = under_test.build_os_setup_commands("apt", "ubuntu2004")
        config_path = "/etc/apt/apt.conf.d/99-mongodb-package-test"
        self.assertIn(config_path, config_command)

        with tempfile.TemporaryDirectory() as temp_dir:
            config_file = Path(temp_dir) / "apt.conf"
            subprocess.run(
                ["bash", "-c", config_command.replace(config_path, shlex.quote(str(config_file)))],
                check=True,
            )
            self.assertEqual(
                config_file.read_text().splitlines(),
                [
                    "Acquire::Retries 3;",
                    "Acquire::http::Timeout 20;",
                    "Acquire::https::Timeout 20;",
                ],
            )

    def test_debian11_update_disables_expired_release_metadata_check(self) -> None:
        update_command = under_test.build_update_command("apt", "debian11")

        self.assertIn(under_test.DEBIAN11_APT_UPDATE_OPTION, update_command)

    def test_other_os_update_command_is_unchanged(self) -> None:
        self.assertEqual(
            under_test.PACKAGE_MANAGER_COMMANDS["apt"]["update"],
            under_test.build_update_command("apt", "debian12"),
        )

    def test_debian11_setup_uses_complete_security_repository_fallback(self) -> None:
        config_command, *repository_commands = under_test.build_os_setup_commands("apt", "debian11")
        self.assertIn("Acquire::Retries", config_command)
        self.assertEqual(
            [
                "sed -i 's|deb.debian.org/debian-security|"
                f"{under_test.DEBIAN11_ARCHIVE_SECURITY_REPOSITORY}|g' /etc/apt/sources.list",
                f"apt-get {under_test.DEBIAN11_APT_UPDATE_OPTION} update || true",
                "if ! ls /var/lib/apt/lists/*archive.debian.org_debian-security_dists_"
                "bullseye-security* > /dev/null 2>&1; then "
                "sed -i 's|"
                f"{under_test.DEBIAN11_ARCHIVE_SECURITY_REPOSITORY}|"
                f"{under_test.DEBIAN11_SNAPSHOT_SECURITY_REPOSITORY}"
                "|g' /etc/apt/sources.list; fi",
            ],
            repository_commands,
        )

    def test_apt_configuration_is_omitted_for_other_package_managers(self) -> None:
        self.assertEqual([], under_test.build_os_setup_commands("yum", "rhel90"))
        self.assertEqual([], under_test.build_os_setup_commands("zypper", "suse15"))

    def test_release_package_test_args_include_system_library_skip(self):
        self.assertEqual(
            [
                "--edition",
                "enterprise",
                "--platform",
                "ubuntu2404",
                "--package-kind",
                "server",
                "--skip-system-library-check",
                "package.tgz",
            ],
            under_test.build_package_test_internal_args(
                "enterprise", "ubuntu2404", ["package.tgz"], skip_system_library_check=True
            ),
        )

    def test_branch_package_test_args_do_not_include_system_library_skip(self):
        args = under_test.build_package_test_internal_args(
            "enterprise", "ubuntu2404", ["package.tgz"]
        )

        self.assertNotIn("--skip-system-library-check", args)

    def test_crypt_package_test_args_select_crypt_v1(self):
        self.assertEqual(
            [
                "--edition",
                "enterprise",
                "--platform",
                "rhel88",
                "--package-kind",
                "crypt_v1",
                "crypt.tgz",
            ],
            under_test.build_package_test_internal_args(
                "enterprise", "rhel88", ["crypt.tgz"], package_kind="crypt_v1"
            ),
        )


if __name__ == "__main__":
    unittest.main()
