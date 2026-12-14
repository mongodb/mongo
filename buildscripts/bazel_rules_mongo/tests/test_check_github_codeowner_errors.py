"""Tests for the base/head comparison in check_github_codeowner_errors."""

import contextlib
import io
import os
import tempfile
import unittest
from unittest import mock

import requests

import buildscripts.bazel_rules_mongo.codeowners.check_github_codeowner_errors as check

BASE_SHA = "b" * 40
HEAD_SHA = "a" * 40
MERGE_BASE_SHA = "c" * 40

STALE_RULE = {
    "kind": "Unknown owner",
    "line": 1,
    "column": 2,
    "source": "/foo.java @gone-user",
    "suggestion": "make sure @gone-user exists",
    "message": "Unknown owner",
}


def run_main(errors_by_ref: dict, merge_base_sha: str = MERGE_BASE_SHA):
    """Runs main() with GitHub calls mocked; returns (status, stdout, refs queried)."""
    queried = []
    original_dir = os.getcwd()
    # main() chdir()s into the workspace; restore so later tests keep a valid cwd.
    self_cleanup = contextlib.ExitStack()
    self_cleanup.callback(os.chdir, original_dir)

    def fake_fetch(_org, _repo, ref, _token):
        queried.append(ref)
        return errors_by_ref[ref]

    with tempfile.TemporaryDirectory() as workspace:
        expansions = os.path.join(workspace, "expansions.yml")
        with open(expansions, "w", encoding="utf8") as f:
            f.write("github_org: o\ngithub_repo: r\ngithub_pr_number: 1\ngithub_token: t\n")
        stdout = io.StringIO()
        with (
            mock.patch.dict(os.environ, {"BUILD_WORKSPACE_DIRECTORY": workspace}),
            mock.patch("sys.argv", ["check", "--expansions-file", expansions]),
            mock.patch.object(
                check,
                "get_pr_info",
                return_value={"headRefOid": HEAD_SHA, "baseRefOid": BASE_SHA, "title": "t"},
            ),
            mock.patch.object(check, "get_merge_base_sha", return_value=merge_base_sha),
            mock.patch.object(check, "fetch_codeowners_errors", side_effect=fake_fetch),
            contextlib.redirect_stdout(stdout),
        ):
            with self_cleanup:
                status = check.main()
    return status, stdout.getvalue(), queried


class TestMergeBaseComparison(unittest.TestCase):
    def test_stale_branch_error_is_not_new(self):
        # Head carries the stale rule inherited from the merge-base; the base tip has since
        # rewritten it, so it is absent there.
        status, _, queried = run_main(
            {HEAD_SHA: [STALE_RULE], MERGE_BASE_SHA: [STALE_RULE], BASE_SHA: []}
        )
        self.assertEqual(status, check.STATUS_OK)
        self.assertNotIn(BASE_SHA, queried)

    def test_error_introduced_by_pr_fails_with_rebase_hint(self):
        status, out, _ = run_main({HEAD_SHA: [STALE_RULE], MERGE_BASE_SHA: [], BASE_SHA: []})
        self.assertEqual(status, check.STATUS_ERROR)
        self.assertIn("New errors: 1", out)
        self.assertIn(MERGE_BASE_SHA[:7], out)
        self.assertIn("rebase", out)


class TestGetMergeBaseSha(unittest.TestCase):
    def test_returns_merge_base_from_compare_api(self):
        resp = mock.Mock()
        resp.json.return_value = {"merge_base_commit": {"sha": MERGE_BASE_SHA}}
        with mock.patch.object(check.requests, "get", return_value=resp) as get:
            sha = check.get_merge_base_sha("o", "r", BASE_SHA, HEAD_SHA, "t")
        self.assertEqual(sha, MERGE_BASE_SHA)
        self.assertIn(f"{BASE_SHA}...{HEAD_SHA}", get.call_args.args[0])

    def test_falls_back_to_base_on_request_error(self):
        with mock.patch.object(check.requests, "get", side_effect=requests.ConnectionError()):
            sha = check.get_merge_base_sha("o", "r", BASE_SHA, HEAD_SHA, "t")
        self.assertEqual(sha, BASE_SHA)


if __name__ == "__main__":
    unittest.main()
