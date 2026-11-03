"""Verify packaged Bazel data survives handoff to a fresh native test worker."""

import os
import shutil
import stat
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

import yaml


class TestRunfilesArchiveTest(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = Path(os.environ["TEST_SRCDIR"]) / os.environ["TEST_WORKSPACE"]

    def test_runtime_data_is_packaged_and_restored(self) -> None:
        repo = self.repo
        archive = repo / "bazel/install_rules/runtime_fixture_archive.tgz"
        data_path = "bazel/install_rules/test_runfiles_data"
        expected_files = {"golden.txt", "libextension.so", "libextension.so.sig", "key.asc"}
        with tarfile.open(archive) as packaged:
            self.assertEqual(
                {f"dist-test/runfiles/_main/{data_path}/{name}" for name in expected_files},
                {member.name.removeprefix("./") for member in packaged if member.isfile()},
            )
        functions = yaml.safe_load(
            (repo / "etc/evergreen_yml_components/definitions.yml").read_text()
        )["functions"]
        extract = functions["fetch cross test archive"][1]["params"]["script"]
        with tempfile.TemporaryDirectory() as directory:
            worker = Path(directory)
            (worker / "src").mkdir()
            shutil.copy(archive, worker / "src/cross-test-binaries.tgz")
            subprocess.run(["bash", "-c", extract], cwd=worker, check=True)
            for name in expected_files:
                for base in (worker / "src", worker / "src/bazel-bin/install/runfiles/_main"):
                    fixture = base / data_path / name
                    self.assertEqual("runtime-fixture\n", fixture.read_text())
                    # Certificate rotation tests preserve the fixture's permissions
                    # when copying it, then overwrite or truncate the copy.
                    self.assertTrue(fixture.stat().st_mode & stat.S_IWUSR, fixture)
                    copied = worker / "copied-fixture"
                    shutil.copy2(fixture, copied)
                    copied.write_text("rotated-fixture\n")

    def test_native_runfiles_use_bazels_utc_timezone(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            worker = Path(directory)
            (worker / "src").mkdir()
            (worker / "evergreen").mkdir()
            script = worker / "evergreen/resmoke_tests_execute.sh"
            shutil.copyfile(self.repo / "evergreen/resmoke_tests_execute.sh", script)
            # Skip the test invocation while exercising the real script's environment setup.
            (script.parent / "prelude.sh").write_text(
                "disable_unit_tests=true\ncedar_user=fixture\ncedar_api_key=fixture\n"
            )
            for has_runfiles in (False, True):
                with self.subTest(has_runfiles=has_runfiles):
                    environment = {"PATH": os.environ["PATH"], "TZ": "America/New_York"}
                    if has_runfiles:
                        environment["test_runfiles_dir"] = "bazel-bin/install/runfiles"
                    result = subprocess.run(
                        [
                            "bash",
                            "-c",
                            'source "$1"; printf "%s\\n" "$TZ" "${RUNFILES_DIR:-}"',
                            "native-env-test",
                            str(script),
                        ],
                        cwd=worker,
                        env=environment,
                        check=True,
                        capture_output=True,
                        text=True,
                    )
                    self.assertEqual(
                        [
                            "UTC" if has_runfiles else "America/New_York",
                            str(worker / "src/bazel-bin/install/runfiles") if has_runfiles else "",
                        ],
                        result.stdout.splitlines(),
                    )


if __name__ == "__main__":
    unittest.main()
