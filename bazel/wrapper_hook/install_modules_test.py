"""Unit tests for bazel.wrapper_hook.install_modules."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock
from unittest.mock import patch

from bazel.wrapper_hook import install_modules


class InstallModulesTest(unittest.TestCase):
    def test_wrapper_dependencies_use_the_host_platform(self) -> None:
        for first_returncode in (0, 1):
            with (
                self.subTest(first_returncode=first_returncode),
                tempfile.TemporaryDirectory() as tmp,
            ):
                repo_root = Path(tmp)
                (repo_root / "poetry.lock").write_text("test lockfile", encoding="utf-8")
                with (
                    patch.object(install_modules, "REPO_ROOT", repo_root),
                    patch.object(install_modules.tempfile, "gettempdir", return_value=tmp),
                    patch.object(
                        install_modules, "search_for_modules", side_effect=[["pyyaml"], []]
                    ),
                    patch.object(install_modules, "setup_python_path"),
                    patch.object(install_modules.subprocess, "run") as run,
                ):
                    run.return_value.returncode = first_returncode
                    install_modules.install_modules(
                        "bazel", ["build", "--config=linux-s390x-rhel9-cross-gcc-arm64"]
                    )
                    self.assertEqual(run.call_count, 1 if first_returncode == 0 else 2)
                    for call in run.call_args_list:
                        self.assertIn(
                            "--platforms=@internal_platforms_do_not_use//host", call.args[0]
                        )


class BootstrapModulesTest(unittest.TestCase):
    def test_second_phase_only_reapplies_python_path(self):
        with (
            mock.patch.dict(
                os.environ,
                {install_modules.MODULES_READY_ENV: "1"},
                clear=True,
            ),
            mock.patch.object(install_modules, "setup_python_path") as mock_setup,
            mock.patch.object(install_modules, "install_modules") as mock_install,
            mock.patch.object(install_modules.os, "execve") as mock_execve,
        ):
            install_modules.bootstrap_modules("bazel", ["bazel", "build", "//:lint"])
            self.assertNotIn(install_modules.MODULES_READY_ENV, os.environ)

        mock_setup.assert_called_once_with()
        mock_install.assert_not_called()
        mock_execve.assert_not_called()

    def test_restarted_hook_does_not_skip_nested_hook_dependency_check(self) -> None:
        child_script = (
            "import sys\n"
            "from unittest import mock\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "from bazel.wrapper_hook import install_modules\n"
            "with (\n"
            "    mock.patch.object(install_modules, 'install_modules', return_value=False) as install,\n"
            "    mock.patch.object(install_modules, 'setup_python_path'),\n"
            "):\n"
            "    install_modules.bootstrap_modules('bazel', ['bazel', 'build', '//:lint'])\n"
            "print(install.call_count)\n"
        )
        with (
            mock.patch.dict(os.environ, {install_modules.MODULES_READY_ENV: "1"}),
            mock.patch.object(install_modules, "setup_python_path"),
            mock.patch.object(install_modules, "install_modules") as mock_install,
        ):
            install_modules.bootstrap_modules("bazel", ["bazel", "build", "//:lint"])
            output = subprocess.check_output(
                [sys.executable, "-c", child_script, str(install_modules.REPO_ROOT)],
                text=True,
            )

        mock_install.assert_not_called()
        self.assertEqual(output.strip(), "1")

    def test_first_phase_returns_without_reexec_when_no_install_needed(self):
        with (
            mock.patch.dict(os.environ, {}, clear=True),
            mock.patch.object(
                install_modules, "install_modules", return_value=False
            ) as mock_install,
            mock.patch.object(install_modules.os, "execve") as mock_execve,
        ):
            install_modules.bootstrap_modules("bazel", ["bazel", "build", "//:lint"])

        mock_install.assert_called_once_with("bazel", ["bazel", "build", "//:lint"])
        mock_execve.assert_not_called()

    def test_first_phase_reexecs_after_nested_install(self):
        argv = ["wrapper_hook.py", "bazel", "build", "//:lint"]
        with (
            mock.patch.dict(os.environ, {}, clear=True),
            mock.patch.object(
                install_modules, "install_modules", return_value=True
            ) as mock_install,
            mock.patch.object(install_modules.os, "execve") as mock_execve,
            mock.patch.object(install_modules.platform, "system", return_value="Linux"),
            mock.patch.object(install_modules.subprocess, "run") as mock_run,
            mock.patch.object(install_modules.sys, "executable", "/tmp/repo-python"),
            mock.patch.object(install_modules.sys, "argv", argv),
        ):
            install_modules.bootstrap_modules("bazel", argv[1:])

        mock_install.assert_called_once_with("bazel", argv[1:])
        mock_execve.assert_called_once()
        exec_path, exec_argv, exec_env = mock_execve.call_args.args
        self.assertEqual(exec_path, "/tmp/repo-python")
        self.assertEqual(exec_argv, ["/tmp/repo-python", *argv])
        self.assertEqual(exec_env[install_modules.MODULES_READY_ENV], "1")
        mock_run.assert_not_called()

    def test_windows_restart_waits_for_arguments_file_and_propagates_exit_code(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "restarted hook.py"
            args_file = Path(tmp) / "wrapper args.txt"
            script.write_text(
                "import os, pathlib, sys\n"
                "pathlib.Path(os.environ['MONGO_BAZEL_WRAPPER_ARGS']).write_text(\n"
                "    os.environ['MONGO_BAZEL_WRAPPER_MODULES_READY'] + '|' + sys.argv[1],\n"
                "    encoding='utf-8',\n"
                ")\n"
                "sys.exit(int(sys.argv[2]))\n",
                encoding="utf-8",
            )
            for exit_code in (0, 3, 4, 17):
                with self.subTest(exit_code=exit_code):
                    args_file.unlink(missing_ok=True)
                    argv = [str(script), "argument with spaces", str(exit_code)]
                    with (
                        mock.patch.dict(os.environ, {"MONGO_BAZEL_WRAPPER_ARGS": str(args_file)}),
                        mock.patch.object(
                            install_modules.platform, "system", return_value="Windows"
                        ),
                        mock.patch.object(
                            install_modules, "install_modules", return_value=True
                        ) as mock_install,
                        mock.patch.object(install_modules.os, "execve") as mock_execve,
                        mock.patch.object(install_modules.sys, "argv", argv),
                    ):
                        os.environ.pop(install_modules.MODULES_READY_ENV, None)
                        with self.assertRaises(SystemExit) as raised:
                            install_modules.bootstrap_modules("bazel", argv[1:])

                    self.assertEqual(raised.exception.code, exit_code)
                    self.assertEqual(
                        args_file.read_text(encoding="utf-8"), "1|argument with spaces"
                    )
                    mock_install.assert_called_once_with("bazel", argv[1:])
                    mock_execve.assert_not_called()


if __name__ == "__main__":
    unittest.main()
