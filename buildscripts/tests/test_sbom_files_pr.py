#!/usr/bin/env python3
"""Unit tests for buildscripts/sbom/sbom_files_pr.py."""

import json
import unittest
from unittest import mock

# sbom_files_pr.py is a script (not importable as-is at module scope because it does its work
# under `if __name__ == "__main__":`), so we exercise its top-level helper functions directly
# and re-implement the reset-onto-base-tip logic's call shape via mocked PyGithub objects.
from buildscripts.sbom import sbom_files_pr


class TestBranchResetOntoBaseTip(unittest.TestCase):
    """Verifies reset_branch_onto_base() always parents the new commit on the base branch's
    current tip (not the PR branch's own prior tip), and force-updates an existing ref rather
    than relying on a fast-forward.
    """

    def test_new_commit_parent_is_base_tip_not_stale_pr_branch_tip(self):
        repo = mock.MagicMock()
        base_branch_obj = mock.MagicMock()
        base_branch_obj.commit.sha = "BASE_TIP_SHA"
        repo.get_branch.return_value = base_branch_obj
        repo.get_git_commit.return_value = "BASE_COMMIT_OBJ"

        new_commit = mock.MagicMock()
        new_commit.sha = "NEW_COMMIT_SHA"
        repo.create_git_commit.return_value = new_commit

        # Existing (stale) ref is present, so ref.edit is exercised, not create_git_ref.
        existing_ref = mock.MagicMock()
        repo.get_git_ref.return_value = existing_ref

        sbom_files_pr.reset_branch_onto_base(
            repo,
            "the-base-branch",
            "SERVER-129061/sbom_update_the-base-branch",
            [("sbom.json", "{}")],
        )

        # The commit must be based on the base branch's tip, resolved by name, never the PR
        # branch's own (possibly stale) prior tip.
        repo.get_branch.assert_called_once_with("the-base-branch")
        repo.create_git_commit.assert_called_once_with(mock.ANY, mock.ANY, ["BASE_COMMIT_OBJ"])
        # Updating an existing ref onto a rewritten history requires force=True.
        existing_ref.edit.assert_called_once_with("NEW_COMMIT_SHA", force=True)
        repo.create_git_ref.assert_not_called()

    def test_creates_ref_when_branch_does_not_exist_yet(self):
        repo = mock.MagicMock()
        base_branch_obj = mock.MagicMock()
        base_branch_obj.commit.sha = "BASE_TIP_SHA"
        repo.get_branch.return_value = base_branch_obj
        repo.get_git_commit.return_value = "BASE_COMMIT_OBJ"

        new_commit = mock.MagicMock()
        new_commit.sha = "NEW_COMMIT_SHA"
        repo.create_git_commit.return_value = new_commit

        repo.get_git_ref.side_effect = sbom_files_pr.GithubException(404, "Not Found", None)

        sbom_files_pr.reset_branch_onto_base(
            repo,
            "the-base-branch",
            "SERVER-129061/sbom_update_the-base-branch",
            [("sbom.json", "{}")],
        )

        repo.create_git_ref.assert_called_once_with(
            ref="refs/heads/SERVER-129061/sbom_update_the-base-branch", sha="NEW_COMMIT_SHA"
        )


class TestMergeQueueDetection(unittest.TestCase):
    """Regression coverage: merge-queue gating is unaffected by the branch-reset change."""

    def test_pr_is_in_merge_queue_true(self):
        repo = mock.MagicMock()
        repo.get_git_matching_refs.return_value = [mock.MagicMock()]
        self.assertTrue(sbom_files_pr.pr_is_in_merge_queue(repo, "v7.0-staging", 123))
        repo.get_git_matching_refs.assert_called_once_with(
            "heads/gh-readonly-queue/v7.0-staging/pr-123-"
        )

    def test_pr_is_in_merge_queue_false(self):
        repo = mock.MagicMock()
        repo.get_git_matching_refs.return_value = []
        self.assertFalse(sbom_files_pr.pr_is_in_merge_queue(repo, "v7.0-staging", 123))

    def test_wait_for_merge_queue_clears_immediately(self):
        repo = mock.MagicMock()
        repo.get_git_matching_refs.return_value = []
        self.assertTrue(
            sbom_files_pr.wait_for_merge_queue(
                repo, "v7.0-staging", 123, poll_seconds=1, max_wait_seconds=5
            )
        )

    def test_wait_for_merge_queue_times_out(self):
        repo = mock.MagicMock()
        repo.get_git_matching_refs.return_value = [mock.MagicMock()]
        with mock.patch("buildscripts.sbom.sbom_files_pr.time.sleep"):
            self.assertFalse(
                sbom_files_pr.wait_for_merge_queue(
                    repo, "v7.0-staging", 123, poll_seconds=1, max_wait_seconds=2
                )
            )


class TestRequestSsdlcReview(unittest.TestCase):
    """request_ssdlc_review() must always ask for the SSDLC team's review, tolerating the
    already-requested/already-reviewed case but not other failures.
    """

    def test_requests_team_review(self):
        pull_request = mock.MagicMock()
        sbom_files_pr.request_ssdlc_review(pull_request)
        pull_request.create_review_request.assert_called_once_with(
            team_reviewers=[sbom_files_pr.SSDLC_REVIEW_TEAM]
        )

    def test_tolerates_already_requested(self):
        pull_request = mock.MagicMock()
        pull_request.create_review_request.side_effect = sbom_files_pr.GithubException(
            422, "Reviews may only be requested from collaborators.", None
        )
        # Should not raise.
        sbom_files_pr.request_ssdlc_review(pull_request)

    def test_reraises_other_errors(self):
        pull_request = mock.MagicMock()
        pull_request.create_review_request.side_effect = sbom_files_pr.GithubException(
            500, "Internal Server Error", None
        )
        with self.assertRaises(sbom_files_pr.GithubException):
            sbom_files_pr.request_ssdlc_review(pull_request)


class TestNormalizeForDiff(unittest.TestCase):
    """normalize_for_diff() must only register changes that matter: component additions and
    removals, and changes to version, purl, cpe, scope, or internal:team_responsible. Anything
    else in the SBOM JSON is noise.
    """

    @staticmethod
    def _sbom(**component_fields):
        component = {"bom-ref": "pkg:a@1.0", "name": "a", "version": "1.0"}
        component.update(component_fields)
        return json.dumps({"components": [component]})

    def _norm(self, content):
        return sbom_files_pr.normalize_for_diff("sbom.json", content)

    def test_reordered_arrays_are_equivalent(self):
        a = {
            "bom-ref": "pkg:a",
            "properties": [
                {"name": "internal:team_responsible", "value": "X"},
                {"name": "other", "value": "1"},
            ],
        }
        b = {"bom-ref": "pkg:b"}
        original = json.dumps({"components": [a, b]})
        reordered = json.dumps({"components": [b, {**a, "properties": a["properties"][::-1]}]})
        self.assertEqual(self._norm(original), self._norm(reordered))

    def test_metadata_changes_are_ignored(self):
        original = '{"metadata": {"timestamp": "2026-09-11", "tools": [{"version": "1"}]}}'
        bumped = '{"metadata": {"timestamp": "2026-09-14", "tools": [{"version": "2"}]}}'
        self.assertEqual(self._norm(original), self._norm(bumped))

    def test_irrelevant_component_fields_are_ignored(self):
        original = self._sbom(
            licenses=[{"license": {"id": "MIT"}}],
            evidence={"occurrences": [{"location": "x"}]},
            properties=[{"name": "internal:other", "value": "1"}],
        )
        changed = self._sbom(
            licenses=[{"license": {"id": "Apache-2.0"}}],
            evidence={"occurrences": [{"location": "y"}]},
            properties=[{"name": "internal:other", "value": "2"}],
            description="new",
        )
        self.assertEqual(self._norm(original), self._norm(changed))

    def test_dependencies_changes_are_ignored(self):
        original = '{"components": [], "dependencies": [{"ref": "a"}]}'
        changed = '{"components": [], "dependencies": [{"ref": "b"}]}'
        self.assertEqual(self._norm(original), self._norm(changed))

    def test_relevant_component_field_changes_are_detected(self):
        base = self._sbom(purl="pkg:a@1.0", cpe="cpe:a", scope="required")
        for field, value in [
            ("version", "2.0"),
            ("purl", "pkg:a@2.0"),
            ("cpe", "cpe:b"),
            ("scope", "optional"),
        ]:
            with self.subTest(field=field):
                changed = self._sbom(purl="pkg:a@1.0", cpe="cpe:a", scope="required")
                changed = json.loads(changed)
                changed["components"][0][field] = value
                self.assertNotEqual(self._norm(base), self._norm(json.dumps(changed)))

    def test_team_responsible_change_is_detected(self):
        prop = lambda v: [{"name": "internal:team_responsible", "value": v}]  # noqa: E731
        self.assertNotEqual(
            self._norm(self._sbom(properties=prop("Team A"))),
            self._norm(self._sbom(properties=prop("Team B"))),
        )
        self.assertNotEqual(
            self._norm(self._sbom()),
            self._norm(self._sbom(properties=prop("Team A"))),
        )

    def test_component_added_or_removed_is_detected(self):
        one = '{"components": [{"bom-ref": "pkg:a"}]}'
        two = '{"components": [{"bom-ref": "pkg:a"}, {"bom-ref": "pkg:b"}]}'
        self.assertNotEqual(self._norm(one), self._norm(two))
        self.assertNotEqual(self._norm(two), self._norm(one))

    def test_new_file_placeholder_differs_from_real_content(self):
        self.assertNotEqual(self._norm(""), self._norm('{"components": []}'))

    def test_non_json_file_falls_back_to_whitespace_insensitive_text_compare(self):
        self.assertEqual(
            sbom_files_pr.normalize_for_diff("README.third_party.md", "a  b\nc"),
            sbom_files_pr.normalize_for_diff("README.third_party.md", "a b c"),
        )
        self.assertNotEqual(
            sbom_files_pr.normalize_for_diff("README.third_party.md", "a b c"),
            sbom_files_pr.normalize_for_diff("README.third_party.md", "a b d"),
        )

    def test_invalid_json_falls_back_to_text_compare(self):
        # Shouldn't happen for real SBOM files, but must not raise.
        self.assertEqual(self._norm("not json"), self._norm("not json"))


if __name__ == "__main__":
    unittest.main()
