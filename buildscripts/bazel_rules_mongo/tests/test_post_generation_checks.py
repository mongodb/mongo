"""Tests for the aggregate verdict in post_generation_checks."""

import contextlib
import io
import unittest
from unittest import mock

import buildscripts.bazel_rules_mongo.codeowners.codeowners_generate as codeowners_generate

VALIDATOR_PATH = "/usr/bin/validator"
BINARY_PATH = "/usr/bin/codeowners"
EXPANSIONS_FILE = "expansions.yml"
BRANCH = "master"
CODEOWNERS_FILE = ".github/CODEOWNERS"


def run_post_generation_checks(
    should_run_validation: bool = True, should_check_new_files: bool = True
):
    stdout = io.StringIO()
    with contextlib.redirect_stdout(stdout):
        status = codeowners_generate.post_generation_checks(
            VALIDATOR_PATH,
            should_run_validation,
            BINARY_PATH,
            should_check_new_files,
            EXPANSIONS_FILE,
            BRANCH,
            CODEOWNERS_FILE,
        )
    return status, stdout.getvalue()


@mock.patch.object(codeowners_generate, "check_banned_codeowners", return_value=0)
@mock.patch.object(codeowners_generate, "check_orphaned_files", return_value=0)
@mock.patch.object(codeowners_generate, "check_new_files", return_value=0)
@mock.patch.object(codeowners_generate, "validate_generated_codeowners", return_value=0)
class TestPostGenerationChecks(unittest.TestCase):
    def test_all_passing_prints_single_success_verdict(self, *_):
        status, out = run_post_generation_checks()
        self.assertEqual(status, 0)
        self.assertIn("CODEOWNERS validation successful!", out)
        self.assertEqual(out.count("CODEOWNERS validation"), 1)

    def test_failing_check_named_in_verdict(self, *_):
        codeowners_generate.validate_generated_codeowners.return_value = 1
        status, out = run_post_generation_checks()
        self.assertEqual(status, 1)
        self.assertIn("CODEOWNERS validation FAILED!", out)
        self.assertIn("generated CODEOWNERS validation", out)

    def test_all_failing_checks_named_in_verdict(self, *_):
        codeowners_generate.validate_generated_codeowners.return_value = 1
        codeowners_generate.check_new_files.return_value = 1
        codeowners_generate.check_orphaned_files.return_value = 1
        codeowners_generate.check_banned_codeowners.return_value = 1
        status, out = run_post_generation_checks()
        self.assertEqual(status, 1)
        self.assertIn("generated CODEOWNERS validation", out)
        self.assertIn("new files ownership", out)
        self.assertIn("orphaned files", out)
        self.assertIn("banned codeowners", out)

    def test_checks_still_run_after_an_earlier_failure(self, *_):
        codeowners_generate.check_new_files.return_value = 1
        status, out = run_post_generation_checks()
        self.assertEqual(status, 1)
        # Later checks still run so the log shows every failure...
        codeowners_generate.check_orphaned_files.assert_called_once()
        codeowners_generate.check_banned_codeowners.assert_called_once()
        # ...but only the actually-failing checks are named in the verdict.
        self.assertIn("new files ownership", out)
        self.assertNotIn("orphaned files", out)
        self.assertNotIn("banned codeowners", out)

    def test_disabled_checks_are_skipped_and_not_in_verdict(self, *_):
        status, out = run_post_generation_checks(
            should_run_validation=False, should_check_new_files=False
        )
        self.assertEqual(status, 0)
        codeowners_generate.validate_generated_codeowners.assert_not_called()
        codeowners_generate.check_new_files.assert_not_called()
        codeowners_generate.check_orphaned_files.assert_not_called()
        self.assertIn("CODEOWNERS validation successful!", out)


@mock.patch.object(codeowners_generate, "check_banned_codeowners", return_value=0)
@mock.patch.object(codeowners_generate, "check_orphaned_files", return_value=0)
@mock.patch.object(codeowners_generate, "check_new_files", return_value=0)
@mock.patch.object(codeowners_generate, "run_validator", return_value=0)
class TestRealValidationWrapper(unittest.TestCase):
    def test_wrapper_does_not_print_its_own_success_line(self, *_):
        # Runs the real validate_generated_codeowners (only run_validator is
        # mocked), so a reintroduced wrapper-level success print would be
        # caught here as a duplicate alongside the aggregate verdict.
        status, out = run_post_generation_checks()
        self.assertEqual(status, 0)
        self.assertIn("Validating generated CODEOWNERS file...", out)
        self.assertEqual(out.count("successful!"), 1)


if __name__ == "__main__":
    unittest.main()
