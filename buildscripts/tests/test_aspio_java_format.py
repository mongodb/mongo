"""Unit tests for aspio_java_format.py."""

import contextlib
import io
import os
import stat
import subprocess
import tempfile
import textwrap
import unittest
import unittest.mock
from pathlib import Path

from buildscripts import aspio_java_format

SERVICE = aspio_java_format.ASPIO_DIR + "src/main/java/Service.java"
SERVICE_TEST = aspio_java_format.ASPIO_DIR + "src/test/java/ServiceTest.java"


class AspioJavaFormatTest(unittest.TestCase):
    def setUp(self):
        self._dir = tempfile.TemporaryDirectory()
        self.root = Path(self._dir.name)
        subprocess.run(["git", "init", "--quiet"], cwd=self.root, check=True)
        for path in (SERVICE, SERVICE_TEST, aspio_java_format.ASPIO_DIR + "pom.xml", "Other.java"):
            (self.root / path).parent.mkdir(parents=True, exist_ok=True)
            (self.root / path).write_text("class A {}\n")
        self.calls = self.root / "calls.txt"

    def tearDown(self):
        self._dir.cleanup()

    def fake_formatter(self, *, exit_code: int = 0, stdout: str = "") -> Path:
        if os.name == "nt":
            # Windows cannot execute the POSIX script below; subprocess runs batch files.
            formatter = self.root / "google-java-format.bat"
            stdout_file = self.root / "formatter-stdout.txt"
            stdout_file.write_text(stdout)
            formatter.write_text(
                textwrap.dedent(
                    f"""\
                    @echo off
                    echo %* >> "{self.calls}"
                    type "{stdout_file}"
                    exit /b {exit_code}
                    """
                )
            )
            return formatter
        formatter = self.root / "google-java-format"
        formatter.write_text(
            textwrap.dedent(
                f"""\
                #!/bin/sh
                echo "$@" >> {self.calls}
                printf '{stdout}'
                exit {exit_code}
                """
            )
        )
        formatter.chmod(formatter.stat().st_mode | stat.S_IEXEC)
        return formatter

    def run_main(self, formatter: Path, *args: str) -> tuple[int, str]:
        output = io.StringIO()
        with (
            unittest.mock.patch.dict(os.environ, {"BUILD_WORKSPACE_DIRECTORY": str(self.root)}),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(output),
        ):
            code = aspio_java_format.main(["--google-java-format", str(formatter), *args])
        return code, output.getvalue()

    def test_selects_only_existing_aspio_java_files(self):
        self.assertEqual(
            aspio_java_format.aspio_java_files(self.root, []), sorted([SERVICE, SERVICE_TEST])
        )
        self.assertEqual(
            aspio_java_format.aspio_java_files(
                self.root, [SERVICE, "Other.java", aspio_java_format.ASPIO_DIR + "Missing.java"]
            ),
            [SERVICE],
        )

    def test_check_passes_files_in_dry_run_mode(self):
        code, output = self.run_main(self.fake_formatter(), SERVICE)
        self.assertEqual(code, 0, output)
        self.assertEqual(
            self.calls.read_text().split(),
            ["--dry-run", "--set-exit-if-changed", "--skip-reflowing-long-strings", SERVICE],
        )

    def test_check_lists_unformatted_files(self):
        code, output = self.run_main(self.fake_formatter(exit_code=1, stdout=f"{SERVICE}\\n"))
        self.assertEqual(code, 1)
        self.assertIn(SERVICE, output)
        self.assertIn("bazel run lint --fix", output)

    def test_fix_replaces_every_aspio_file(self):
        code, output = self.run_main(self.fake_formatter(), "--fix")
        self.assertEqual(code, 0, output)
        self.assertEqual(
            self.calls.read_text().split(),
            ["--replace", "--skip-reflowing-long-strings", SERVICE, SERVICE_TEST],
        )

    def test_no_aspio_files_does_not_run_the_formatter(self):
        code, output = self.run_main(self.fake_formatter(), "Other.java")
        self.assertEqual(code, 0, output)
        self.assertFalse(self.calls.exists())


if __name__ == "__main__":
    unittest.main()
