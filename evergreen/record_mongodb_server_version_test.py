from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

import yaml

SCRIPT = pathlib.Path(__file__).with_name("record_mongodb_server_version.sh")
REPO_ROOT = SCRIPT.parents[1]


class RecordMongoDBServerVersionTest(unittest.TestCase):
    def test_native_recording_task_uses_archived_version(self) -> None:
        config = yaml.safe_load(
            (REPO_ROOT / "etc/evergreen_yml_components/tasks/compile_tasks_shared.yml").read_text()
        )
        task = next(
            task for task in config["tasks"] if task["name"] == "record_mongodb_server_version"
        )
        cases = (("9.0.0", "", "tar xzvf"), ("9.0.0-patch-test-version-id", ".exe", "unzip -q"))
        for version, extension, extraction_command in cases:
            with self.subTest(version=version), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir)
                src = root / "src"
                evergreen_dir = src / "evergreen"
                evergreen_dir.mkdir(parents=True)
                shutil.copy2(SCRIPT, evergreen_dir)
                (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
                (evergreen_dir / "run_python_script.sh").write_text(
                    'cd src\nexec "$PYTHON" "$@"\n', encoding="utf-8"
                )
                functions = evergreen_dir / "functions"
                functions.mkdir()
                shutil.copy2(REPO_ROOT / "evergreen/functions/binaries_extract.py", functions)
                stale_binary = src / "bazel-bin/install/bin/mongod"
                stale_binary.parent.mkdir(parents=True)
                stale_binary.write_text(
                    '#!/bin/sh\necho "branch-default-version"\n', encoding="utf-8"
                )
                stale_binary.chmod(0o755)
                archived_binary = root / f"mongod{extension}"
                archived_binary.write_text(f'#!/bin/sh\necho "{version}"\n', encoding="utf-8")
                archived_binary.chmod(0o755)
                archive = (
                    src / "mongo-binaries.tgz"
                )  # The Evergreen download name for both formats.
                binary_path = f"dist-test/bin/{archived_binary.name}"
                if extension:
                    with zipfile.ZipFile(archive, "w") as contents:
                        contents.write(archived_binary, binary_path)
                else:
                    with tarfile.open(archive, "w:gz") as contents:
                        contents.add(archived_binary, arcname=binary_path)

                expansions = {
                    "exe": extension,
                    "version_record_extraction_command": extraction_command,
                }
                for command in task["commands"]:
                    if command.get("command") != "subprocess.exec":
                        continue
                    args = [
                        re.sub(
                            r"\$\{([^|}]+)\|([^}]*)\}",
                            lambda m: expansions.get(m[1], m[2]),
                            arg,
                        )
                        for arg in command["params"]["args"]
                    ]
                    result = subprocess.run(
                        [command["params"]["binary"], *args],
                        cwd=root,
                        env={**os.environ, "PYTHON": sys.executable},
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(0, result.returncode, result.stdout + result.stderr)

                self.assertEqual(f"{version}\n", (src / "version_info_mongod.txt").read_text())

    def test_macos_release_records_version_from_staged_archive(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            src = root / "src"
            evergreen_dir = src / "evergreen"
            evergreen_dir.mkdir(parents=True)
            shutil.copy2(SCRIPT, evergreen_dir)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            archived_binary = root / "mongod"
            archived_binary.write_text(
                '#!/bin/sh\necho "9.0.0"\necho "version diagnostic" >&2\n', encoding="utf-8"
            )
            archived_binary.chmod(0o755)
            release_dir = src / ".tmp/macos-release-server"
            release_dir.mkdir(parents=True)
            with tarfile.open(release_dir / "dist-test-stripped.tgz", "w:gz") as contents:
                contents.add(archived_binary, arcname="dist-test/bin/mongod")

            result = subprocess.run(
                [
                    "bash",
                    str(evergreen_dir / SCRIPT.name),
                    "./bazel-bin/install/bin/mongod",
                    "version.txt",
                ],
                cwd=root,
                env={**os.environ, "macos_release_archive_dir": str(release_dir)},
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("version diagnostic", result.stderr.splitlines())
            self.assertEqual((src / "version.txt").read_text(), "9.0.0\n")

    def test_missing_archived_binary_does_not_use_stale_bazel_output(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            evergreen_dir = root / "src/evergreen"
            evergreen_dir.mkdir(parents=True)
            shutil.copy2(SCRIPT, evergreen_dir)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            stale_binary = root / "src/bazel-bin/install-dist-test/bin/mongod"
            stale_binary.parent.mkdir(parents=True)
            stale_binary.write_text('#!/bin/sh\necho "branch-default-version"\n', encoding="utf-8")
            stale_binary.chmod(0o755)
            result = subprocess.run(
                [
                    "bash",
                    str(evergreen_dir / SCRIPT.name),
                    "./version-record/dist-test/bin/mongod",
                    "./version_info_mongod.txt",
                ],
                cwd=root,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(0, result.returncode)
            self.assertNotIn(
                "branch-default-version", (root / "src/version_info_mongod.txt").read_text()
            )

    def test_skips_cross_architecture_binary(self) -> None:
        # A foreign-architecture mongod cannot execute on the build host: exec
        # fails with "cannot execute binary file" (status 126). The script must
        # skip the record instead of failing the archive task.
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            evergreen_dir = root / "src" / "evergreen"
            evergreen_dir.mkdir(parents=True)
            script = evergreen_dir / SCRIPT.name
            shutil.copy2(SCRIPT, script)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            binary = root / "src" / "mongod"
            binary.write_bytes(b"\x7fELF\x02\x02\x01\x00foreign-architecture-payload")
            binary.chmod(0o755)
            output = root / "src" / "version.txt"

            result = subprocess.run(
                ["bash", str(script), str(binary), str(output)],
                cwd=root,
                check=False,
                capture_output=True,
                text=True,
            )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("was built for a different architecture", result.stderr)
        self.assertFalse(output.exists())

    def test_uses_declared_install_output_when_convenience_link_is_missing(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            evergreen_dir = root / "src" / "evergreen"
            evergreen_dir.mkdir(parents=True)
            script = evergreen_dir / SCRIPT.name
            shutil.copy2(SCRIPT, script)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            binary = root / "src" / "bazel-bin" / "install-dist-test" / "bin" / "mongod"
            binary.parent.mkdir(parents=True)
            binary.write_text(
                "#!/bin/sh\n" 'printf "declared-output-version\\n"\n',
                encoding="utf-8",
            )
            binary.chmod(0o755)
            output = root / "src" / "version.txt"

            result = subprocess.run(
                [
                    "bash",
                    str(script),
                    "./bazel-bin/install/bin/mongod",
                    str(output),
                ],
                cwd=root,
                check=False,
                capture_output=True,
                text=True,
            )
            output_text = output.read_text(encoding="utf-8")

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "recording version from ./bazel-bin/install-dist-test/bin/mongod", result.stderr
        )
        self.assertEqual(output_text, "declared-output-version\n")

    def test_uses_bazel_out_install_output_when_bazel_bin_is_a_plain_directory(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            evergreen_dir = root / "src" / "evergreen"
            evergreen_dir.mkdir(parents=True)
            script = evergreen_dir / SCRIPT.name
            shutil.copy2(SCRIPT, script)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            binary = (
                root
                / "src"
                / "bazel-out"
                / "ppc-opt"
                / "bin"
                / "install-dist-test"
                / "bin"
                / "mongod"
            )
            binary.parent.mkdir(parents=True)
            binary.write_text(
                "#!/bin/sh\n" 'printf "bazel-out-version\\n"\n',
                encoding="utf-8",
            )
            binary.chmod(0o755)
            (root / "src" / "bazel-bin").mkdir()
            output = root / "src" / "version.txt"

            result = subprocess.run(
                [
                    "bash",
                    str(script),
                    "./bazel-bin/install/bin/mongod",
                    str(output),
                ],
                cwd=root,
                check=False,
                capture_output=True,
                text=True,
            )
            output_text = output.read_text(encoding="utf-8")

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "recording version from ./bazel-out/ppc-opt/bin/install-dist-test/bin/mongod",
            result.stderr,
        )
        self.assertEqual(output_text, "bazel-out-version\n")

    def test_failure_reports_binary_diagnostics_and_preserves_exit_code(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = pathlib.Path(temp_dir)
            evergreen_dir = root / "src" / "evergreen"
            evergreen_dir.mkdir(parents=True)
            script = evergreen_dir / SCRIPT.name
            shutil.copy2(SCRIPT, script)
            (evergreen_dir / "prelude.sh").write_text("", encoding="utf-8")
            binary = root / "src" / "mongod"
            output = root / "src" / "version.txt"
            binary.write_text(
                "#!/bin/sh\n"
                'echo "startup rejected test binary"\n'
                'echo "loader rejected test binary" >&2\n'
                "exit 23\n",
                encoding="utf-8",
            )
            binary.chmod(0o755)

            result = subprocess.run(
                ["bash", str(script), str(binary), str(output)],
                cwd=root,
                check=False,
                capture_output=True,
                text=True,
            )
            output_text = output.read_text(encoding="utf-8")

        self.assertEqual(result.returncode, 23, result.stderr)
        self.assertIn("startup rejected test binary", result.stderr)
        self.assertIn("loader rejected test binary", result.stderr)
        self.assertIn("MongoDB server version command failed", result.stderr)
        self.assertIn(str(binary), result.stderr)
        self.assertEqual(output_text, "startup rejected test binary\n")


if __name__ == "__main__":
    unittest.main()
