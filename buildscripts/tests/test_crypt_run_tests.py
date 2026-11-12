"""Exercise crypt validation when builds and runtime tests use different hosts."""

import os
import platform
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


@unittest.skipUnless(platform.system() == "Linux", "crypt symbol validation runs only on Linux")
class CryptRunTestsTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.root = Path(self.temp_dir.name)
        self.scripts = self.root / "scripts"
        self.scripts.mkdir()
        repo_root = Path(__file__).resolve().parents[2]
        shutil.copy(repo_root / "evergreen/crypt_run_tests.sh", self.scripts)
        (self.scripts / "prelude.sh").touch()
        (self.scripts / "bazel_evergreen_shutils.sh").write_text(
            'bazel_evergreen_shutils::bazel_get_binary_path() { echo "Unexpected Bazel invocation" >&2; return 1; }\n'
        )
        self.install = self.root / "src/bazel-bin/install"
        (self.install / "lib").mkdir(parents=True)
        (self.install / "bin").mkdir()
        (self.install / "lib/mongo_crypt_v1.so").touch()
        self.tools = self.root / "tools"
        self.tools.mkdir()
        names = (
            "analyze_query bson_free get_version get_version_str lib_create lib_destroy "
            "query_analyzer_create query_analyzer_destroy status_create status_destroy "
            "status_get_code status_get_error status_get_explanation"
        ).split()
        symbols = "\n".join(
            f"1: 0 0 FUNC GLOBAL DEFAULT 1 mongo_crypt_v1_{name}@@MONGO_CRYPT_1.0" for name in names
        )
        self._write_executable(
            self.tools / "readelf", f"#!/bin/bash\ncat <<'EOF'\n{symbols}\nEOF\n"
        )

    def _write_executable(self, path: Path, contents: str) -> None:
        path.write_text(contents)
        path.chmod(0o755)

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        env = os.environ | {"PATH": f"{self.tools}:{os.environ['PATH']}"}
        return subprocess.run(
            ["bash", str(self.scripts / "crypt_run_tests.sh"), *args],
            cwd=self.root,
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )

    def test_build_host_checks_symbols_without_running_target_binaries(self) -> None:
        self._write_executable(
            self.install / "bin/mongo_crypt_shlib_test", "#!/bin/bash\nexit 17\n"
        )
        result = self._run("--symbols-only")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertIn("exported symbols test succeeded", result.stdout)
        self.assertNotIn("Unexpected Bazel invocation", result.stderr)

    def test_native_validation_requires_the_test_archive(self) -> None:
        result = self._run("--require-unittests", "--skip-debuggability-test")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("can not find required unit test", result.stdout)

    def test_native_validation_uses_the_release_library_without_bazel(self) -> None:
        self._write_executable(
            self.install / "bin/mongo_crypt_shlib_test",
            '#!/bin/bash\n[[ "${LD_LIBRARY_PATH%%:*}" == "$(realpath bazel-bin/install)/lib" ]]\n',
        )
        result = self._run("--require-unittests", "--skip-debuggability-test")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertIn("unit test succeeded", result.stdout)
        self.assertNotIn("Unexpected Bazel invocation", result.stderr)

    def test_native_test_failure_blocks_validation(self) -> None:
        self._write_executable(
            self.install / "bin/mongo_crypt_shlib_test", "#!/bin/bash\nexit 17\n"
        )
        result = self._run("--require-unittests", "--skip-debuggability-test")
        self.assertEqual(17, result.returncode)

    def test_symbol_failure_blocks_the_build_host(self) -> None:
        self._write_executable(self.tools / "readelf", "#!/bin/bash\necho 'unexpected symbols'\n")
        result = self._run("--symbols-only")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("symbols are not as expected", result.stdout)


if __name__ == "__main__":
    unittest.main()
