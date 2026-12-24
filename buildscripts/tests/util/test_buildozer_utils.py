"""Unit tests for buildscripts.util.buildozer_utils."""

import subprocess
import unittest
from unittest.mock import patch

from buildscripts.util import buildozer_utils as under_test


class TestBuildozerExitCodes(unittest.TestCase):
    def _set_shard_count(self, returncode: int, stderr: str = "") -> None:
        result = subprocess.CompletedProcess("", returncode, stdout="", stderr=stderr)
        with patch.object(under_test.subprocess, "run", return_value=result):
            under_test.bd_set(["//jstests:suite"], "shard_count", "4")

    def test_changed(self):
        self._set_shard_count(0)

    def test_nothing_to_change_is_not_an_error(self):
        self._set_shard_count(3)

    def test_missing_rule(self):
        with self.assertRaises(under_test.BuildozerRuleNotFoundError):
            self._set_shard_count(2, "rule 'suite' not found")

    def test_other_failure(self):
        with self.assertRaises(Exception):
            self._set_shard_count(2, "syntax error")


if __name__ == "__main__":
    unittest.main()
