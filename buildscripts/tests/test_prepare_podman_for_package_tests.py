from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from buildscripts import prepare_podman_for_package_tests


class PreparePodmanForPackageTestsTest(unittest.TestCase):
    def test_docker_package_tasks_skip_preparation(self) -> None:
        runner = mock.Mock()
        with tempfile.TemporaryDirectory() as directory:
            state = pathlib.Path(directory) / "task-3"
            result = prepare_podman_for_package_tests.prepare_podman_for_package_tests(
                {"MONGO_PACKAGE_TEST_STATE_DIR": str(state)}, runner=runner
            )
            self.assertEqual(0, result)
            runner.assert_not_called()
            self.assertFalse(state.exists())

    @unittest.skipUnless(sys.platform == "linux", "Rootless Podman preparation requires Linux")
    def test_package_preparation_recovers_in_an_execution_specific_context(self) -> None:
        calls: list[tuple[list[str], dict[str, object]]] = []

        def runner(argv: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            calls.append((argv, kwargs))
            return subprocess.CompletedProcess(argv, 0, "", "")

        with tempfile.TemporaryDirectory() as directory:
            state = pathlib.Path(directory) / "task-3"
            environment = {
                "MONGO_PACKAGE_TEST_RUNTIME": "podman",
                "MONGO_PACKAGE_TEST_TASK_ID": "task-3",
                "MONGO_PACKAGE_TEST_STATE_DIR": str(state),
                "XDG_RUNTIME_DIR": "/broken/runtime",
                "CONTAINERS_STORAGE_CONF": "/broken/storage.conf",
                "CONTAINERS_CONF": "/broken/containers.conf",
                "CONTAINER_HOST": "ssh://shared-host/run/podman.sock",
                "CONTAINER_CONNECTION": "shared-host",
                "CONTAINERS_CONF_OVERRIDE": "/shared/containers.conf",
                "CONTAINERS_CONF_MODULES": "/shared/module.conf",
                "PODMAN_CONNECTIONS_CONF": "/shared/connections.json",
                "MONGO_LINUX_CONTAINER_ACTIONS": "false",
            }
            result = prepare_podman_for_package_tests.prepare_podman_for_package_tests(
                environment,
                runner=runner,
            )
            self.assertEqual(0, result)
            self.assertEqual("task-3\n", (state / "active").read_text())
            self.assertEqual(
                [command for command, kwargs in calls],
                [
                    ["sudo", "loginctl", "enable-linger", str(os.getuid())],
                    ["podman", "system", "migrate"],
                    ["podman", "rm", "--all", "--force"],
                    ["podman", "system", "reset", "--force"],
                    ["podman", "info"],
                ],
            )
            for name in ("XDG_RUNTIME_DIR", "CONTAINERS_STORAGE_CONF", "CONTAINERS_CONF"):
                value = (state / name).read_text()
                self.assertTrue(pathlib.Path(value).is_relative_to(state))
                self.assertTrue(pathlib.Path(value).exists())
                for command, kwargs in calls[1:]:
                    self.assertEqual(value, kwargs["env"][name])
            self.assertEqual("/broken/runtime", environment["XDG_RUNTIME_DIR"])
            for command, kwargs in calls[1:]:
                for name in (
                    "CONTAINER_HOST",
                    "CONTAINER_CONNECTION",
                    "CONTAINERS_CONF_OVERRIDE",
                    "CONTAINERS_CONF_MODULES",
                    "PODMAN_CONNECTIONS_CONF",
                ):
                    self.assertFalse(name in kwargs["env"], name)

    def test_podman_requires_task_identity_and_state_directory(self) -> None:
        for missing in ("MONGO_PACKAGE_TEST_TASK_ID", "MONGO_PACKAGE_TEST_STATE_DIR"):
            environment = {
                "MONGO_PACKAGE_TEST_RUNTIME": "podman",
                "MONGO_PACKAGE_TEST_TASK_ID": "task-3",
                "MONGO_PACKAGE_TEST_STATE_DIR": "/unused/task-3",
            }
            del environment[missing]
            runner = mock.Mock()
            with self.subTest(missing=missing), self.assertRaises(ValueError):
                prepare_podman_for_package_tests.prepare_podman_for_package_tests(
                    environment, runner=runner
                )
            runner.assert_not_called()

    @unittest.skipUnless(sys.platform == "linux", "Rootless Podman preparation requires Linux")
    def test_stale_pause_failure_does_not_prevent_private_reset(self) -> None:
        calls = []

        def runner(argv, **kwargs):
            calls.append((argv, kwargs))
            if argv == ["podman", "system", "migrate"]:
                return subprocess.CompletedProcess(argv, 125, "", "invalid internal status")
            return subprocess.CompletedProcess(argv, 0, "", "")

        with tempfile.TemporaryDirectory() as directory:
            state = pathlib.Path(directory) / "task-3"
            result = prepare_podman_for_package_tests.prepare_podman_for_package_tests(
                {
                    "MONGO_PACKAGE_TEST_RUNTIME": "podman",
                    "MONGO_PACKAGE_TEST_TASK_ID": "task-3",
                    "MONGO_PACKAGE_TEST_STATE_DIR": str(state),
                },
                runner=runner,
            )
            self.assertEqual(0, result)
            self.assertIn(["podman", "system", "reset", "--force"], [argv for argv, _ in calls])
            self.assertEqual(["podman", "info"], calls[-1][0])
            self.assertTrue((state / "active").exists())
            for argv, kwargs in calls:
                self.assertEqual(60, kwargs["timeout"])

    @unittest.skipUnless(sys.platform == "linux", "Rootless Podman preparation requires Linux")
    def test_reset_recovers_overlay_and_retries_once(self) -> None:
        for reset_failures in (1, 2):
            calls = []
            reset_attempts = 0

            def runner(argv, **kwargs):
                nonlocal reset_attempts
                calls.append(argv)
                if argv == ["podman", "system", "reset", "--force"]:
                    reset_attempts += 1
                    if reset_attempts <= reset_failures:
                        return subprocess.CompletedProcess(
                            argv, 125, "", "overlay permission denied"
                        )
                return subprocess.CompletedProcess(argv, 0, "", "")

            with (
                self.subTest(reset_failures=reset_failures),
                tempfile.TemporaryDirectory() as directory,
            ):
                state = pathlib.Path(directory) / "task-3"
                result = prepare_podman_for_package_tests.prepare_podman_for_package_tests(
                    {
                        "MONGO_PACKAGE_TEST_RUNTIME": "podman",
                        "MONGO_PACKAGE_TEST_TASK_ID": "task-3",
                        "MONGO_PACKAGE_TEST_STATE_DIR": str(state),
                    },
                    runner=runner,
                )
                self.assertEqual(0 if reset_failures == 1 else 125, result)
                self.assertEqual(2, reset_attempts)
                unmount = next(argv for argv in calls if argv[:2] == ["podman", "unshare"])
                self.assertEqual(["umount", "-R", "-l"], unmount[2:5])
                self.assertTrue(pathlib.Path(unmount[-1]).is_relative_to(state))
                self.assertTrue((state / "active").exists())


if __name__ == "__main__":
    unittest.main()
