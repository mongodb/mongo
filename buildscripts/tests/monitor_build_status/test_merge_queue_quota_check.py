"""Tests for the merge-queue quota gate (SERVER-138460)."""

import contextlib
import io
import itertools
import json
import os
import pathlib
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch

import buildscripts.monitor_build_status.merge_queue_quota_check as under_test

# (ticket, team, over_quota, exempt, linked, expected)
CASES = [
    (None, "Query", True, False, frozenset(), under_test.Verdict.UNRESOLVED),  # no ticket
    ("SERVER-1", None, True, False, frozenset(), under_test.Verdict.UNRESOLVED),  # no team
    ("SERVER-1", "Query", None, False, frozenset(), under_test.Verdict.UNRESOLVED),  # no quota
    ("SERVER-1", "Query", False, False, frozenset(), under_test.Verdict.PASS),  # under quota
    ("SERVER-1", "Query", True, True, frozenset(), under_test.Verdict.PASS),  # exempt
    ("SERVER-1", "Query", True, False, frozenset({"BF"}), under_test.Verdict.PASS),  # fixes a BF
    ("SERVER-1", "Query", True, False, frozenset({"SECBUG"}), under_test.Verdict.PASS),
    ("SERVER-1", "Query", True, False, frozenset({"CVE"}), under_test.Verdict.PASS),
    ("SERVER-1", "Query", True, False, frozenset({"SERVER"}), under_test.Verdict.BLOCK),
    ("SERVER-1", "Query", True, False, frozenset(), under_test.Verdict.BLOCK),
    # ordering: an exemption must not rescue an unresolvable ticket
    (None, "Query", True, True, frozenset({"BF"}), under_test.Verdict.UNRESOLVED),
]


class TestDecide(unittest.TestCase):
    def test_decision_table(self):
        for ticket, team, over_quota, exempt, linked, expected in CASES:
            with self.subTest(ticket=ticket, team=team, over_quota=over_quota):
                facts = under_test.Facts(
                    ticket=ticket,
                    team=team,
                    over_quota=over_quota,
                    exempt=exempt,
                    linked_projects=linked,
                )
                self.assertIs(under_test.decide(facts).verdict, expected)

    def test_decision_is_total(self):
        """Every combination must land on a verdict — the table ends in BLOCK."""
        space = itertools.product(
            [None, "SERVER-1", "SERVER-XXX"],
            [None, "Query"],
            [True, False, None],
            [True, False],
            [frozenset(), frozenset({"BF"})],
        )
        for ticket, team, over_quota, exempt, linked in space:
            facts = under_test.Facts(
                ticket=ticket,
                team=team,
                over_quota=over_quota,
                exempt=exempt,
                linked_projects=linked,
            )
            self.assertIn(under_test.decide(facts).verdict, set(under_test.Verdict))


class TestPullRequestFromSubject(unittest.TestCase):
    def test_merge_queue_subject(self):
        self.assertEqual(
            under_test.pull_request_from_subject(
                "GitHub Merge Queue: SERVER-138312 Require wheels (#65719)"
            ),
            65719,
        )

    def test_a_trailing_revision_is_not_a_pull_request(self):
        self.assertEqual(
            under_test.pull_request_from_subject("GitHub Merge Queue: SERVER-1 x (#100) (3dfea65)"),
            100,
        )

    def test_takes_the_last_reference_not_one_in_the_title(self):
        self.assertEqual(
            under_test.pull_request_from_subject("SERVER-123 Fix regression in (#111) (#222)"),
            222,
        )

    def test_no_reference(self):
        self.assertIsNone(under_test.pull_request_from_subject("SERVER-1 no pr"))


class TestTicketFromSubject(unittest.TestCase):
    def test_leading_ticket(self):
        self.assertEqual(
            under_test.ticket_from_subject("GitHub Merge Queue: SERVER-138312 Require wheels (#1)"),
            "SERVER-138312",
        )

    def test_referenced_ticket_is_ignored(self):
        """A subject naming a second ticket in passing must not decide the gate."""
        self.assertEqual(
            under_test.ticket_from_subject(
                "SERVER-999999: refresh the data named in SERVER-888888"
            ),
            "SERVER-999999",
        )

    def test_placeholder_has_no_digits(self):
        # placeholders read as "no ticket", so the gate fails open on them
        self.assertIsNone(under_test.ticket_from_subject("SERVER-XXX: placeholder"))

    def test_wiredtiger_import_has_no_ticket(self):
        """A WT sync subject carries no ticket, so the gate fails open on it.

        This is what exempts WT imports — no special case needed. Their body
        lists WT tickets, which is why only the subject is read.
        """
        self.assertIsNone(
            under_test.ticket_from_subject(
                "GitHub Merge Queue: Import wiredtiger: 4324a8b4 from branch "
                "mongodb-master (#66955)"
            )
        )


class TestLinkedProjects(unittest.TestCase):
    """The fix-work exemption rests entirely on this reading the links."""

    @staticmethod
    def issue(*links):
        return MagicMock(fields=MagicMock(issuelinks=list(links)))

    @staticmethod
    def link(link_type, key, side):
        """A link as the Jira library hands it back."""
        kind = MagicMock()
        kind.name = link_type
        far = "inwardIssue" if side == "outwardIssue" else "outwardIssue"
        return MagicMock(type=kind, **{side: MagicMock(key=key), far: None})

    def test_a_fixes_link_counts(self):
        issue = self.issue(self.link("Fix", "BF-47170", "outwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), {"BF"})

    def test_a_depends_link_counts_on_the_inward_side(self):
        """SERVER is depended on by the BF, so the BF sits on the inward side."""
        issue = self.issue(self.link("Depends", "SECBUG-6225", "inwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), {"SECBUG"})

    def test_related_does_not_count(self):
        """It is a bookmark. Most BFs carry one and it says nothing about a fix."""
        issue = self.issue(self.link("Related", "BF-1", "outwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), frozenset())

    def test_problem_incident_does_not_count(self):
        """It marks the change that caused the failure, not the fix."""
        issue = self.issue(self.link("Problem/Incident", "BF-1", "inwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), frozenset())

    def test_depends_the_other_way_round_does_not_count(self):
        """SERVER depending on the BF is not SERVER fixing it."""
        issue = self.issue(self.link("Depends", "BF-1", "outwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), frozenset())

    def test_fixes_the_other_way_round_does_not_count(self):
        issue = self.issue(self.link("Fix", "BF-1", "inwardIssue"))
        self.assertEqual(under_test.linked_projects(issue), frozenset())

    def test_mixes_and_deduplicates(self):
        issue = self.issue(
            self.link("Depends", "BF-1", "inwardIssue"),
            self.link("Depends", "BF-2", "inwardIssue"),
            self.link("Fix", "AF-9", "outwardIssue"),
            self.link("Related", "BF-3", "outwardIssue"),
            self.link("Fix", "SERVER-139220", "outwardIssue"),
        )
        self.assertEqual(under_test.linked_projects(issue), {"BF", "AF", "SERVER"})

    def test_a_link_without_a_type_is_skipped(self):
        """Ignoring it beats raising, which would fail the whole run open."""
        link = MagicMock(spec=["outwardIssue", "inwardIssue"])
        link.outwardIssue = MagicMock(key="BF-1")
        link.inwardIssue = None
        self.assertEqual(under_test.linked_projects(self.issue(link)), frozenset())

    def test_no_links(self):
        self.assertEqual(under_test.linked_projects(self.issue()), frozenset())

    def test_evidence_keeps_the_type_of_every_link(self):
        """The log has to say why a link did not count, not just that it did not."""
        issue = self.issue(
            self.link("Related", "BF-1", "outwardIssue"),
            self.link("Fix", "AF-2", "outwardIssue"),
        )
        self.assertEqual(
            under_test.links_seen(issue),
            (
                under_test.Link(key="BF-1", link_type="Related", counted=False),
                under_test.Link(key="AF-2", link_type="Fix", counted=True),
            ),
        )

    def test_issue_without_a_links_field(self):
        """The Jira library omits the field entirely when there are no links."""
        self.assertEqual(
            under_test.linked_projects(MagicMock(fields=MagicMock(spec=[]))), frozenset()
        )


class TestAssigneeEmail(unittest.TestCase):
    def test_reads_the_assignee(self):
        issue = MagicMock(fields=MagicMock(assignee=MagicMock(emailAddress="a.b@mongodb.com")))
        self.assertEqual(under_test.assignee_email(issue), "a.b@mongodb.com")

    def test_unassigned(self):
        self.assertIsNone(under_test.assignee_email(MagicMock(fields=MagicMock(assignee=None))))


class TestMainFailsOpen(unittest.TestCase):
    """The gate must never fail a merge-queue build. A crash stops every merge."""

    def setUp(self):
        for name, value in (
            ("CodeLockdownConfig", MagicMock()),
            ("JiraClient", MagicMock()),
            ("JiraAuth", MagicMock()),
            ("approved_emails", frozenset()),
            ("enable_logging", MagicMock()),
            ("read_subject", "SERVER-1 x (#1)"),
        ):
            patcher = (
                patch.object(under_test, name, return_value=value)
                if name in ("approved_emails", "read_subject")
                else patch.object(under_test, name, value)
            )
            patcher.start()
            self.addCleanup(patcher.stop)

    @staticmethod
    def run_main(**kwargs):
        """main() prints the audit; keep it out of the test output."""
        with contextlib.redirect_stdout(io.StringIO()):
            return under_test.main(**kwargs)

    def test_evaluation_raising_returns_zero(self):
        with patch.object(under_test, "evaluate", side_effect=RuntimeError("jira is down")):
            self.assertEqual(self.run_main(commit_message="SERVER-1 x (#1)"), 0)

    def test_the_audit_print_raising_returns_zero(self):
        """A diagnostic must not be able to stop merges."""
        with patch.object(under_test, "evaluate", return_value=(under_test.FAILED, None)):
            with patch.object(under_test, "print_audit", side_effect=RuntimeError("boom")):
                self.assertEqual(self.run_main(commit_message="SERVER-1 x (#1)"), 0)

    def test_the_record_is_written_even_when_evaluation_raises(self):
        """The upload step expects the file; a missing one fails the task."""
        with tempfile.TemporaryDirectory() as tmp:
            path = str(pathlib.Path(tmp) / "verdict.json")
            with patch.object(under_test, "evaluate", side_effect=RuntimeError("jira is down")):
                self.assertEqual(
                    self.run_main(commit_message="SERVER-1 x (#1)", verdict_file=path), 0
                )
            record = json.loads(pathlib.Path(path).read_text(encoding="utf-8"))
        self.assertEqual(record["verdict"], "unresolved")
        self.assertEqual(record["rule"], "lookup-failed")


class TestExemptTeams(unittest.TestCase):
    """A team on the list passes whatever its quota says."""

    def test_an_exempt_team_passes_while_over_quota(self):
        facts = under_test.Facts(
            ticket="SERVER-1",
            team="Atlas Stream Processing Engine",
            over_quota=True,
            exempt_team=True,
        )
        finding = under_test.decide(facts)
        self.assertIs(finding.verdict, under_test.Verdict.PASS)
        self.assertEqual(finding.rule, "exempt-team")

    def test_the_list_is_read_from_the_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "teams:\n"
                "  - Atlas Stream Processing Engine\n"
                "exceptions:\n"
                "  - email: someone@mongodb.com\n"
                "    reason: Example\n",
                encoding="utf-8",
            )
            self.assertEqual(under_test.exempt_teams(str(path)), {"Atlas Stream Processing Engine"})

    def test_a_string_instead_of_a_list_exempts_nobody(self):
        """A bad shape must not exempt anyone, or fail the run open."""
        """Otherwise it iterates into a set of characters."""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "teams: Atlas Stream Processing Engine\nexceptions: []\n", encoding="utf-8"
            )
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.exempt_teams(str(path)), frozenset())

    def test_a_non_string_entry_exempts_nobody(self):
        """A bad shape must not exempt anyone, or fail the run open."""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("teams:\n  - 42\nexceptions: []\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.exempt_teams(str(path)), frozenset())

    def test_no_teams_key_is_not_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("exceptions: []\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.exempt_teams(str(path)), frozenset())

    def test_a_non_mapping_document_exempts_nobody(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("- just a list\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.exempt_teams(str(path)), frozenset())


class TestExemptAutomation(unittest.TestCase):
    """A PR opened by an exempt app passes."""

    def test_an_automation_pr_passes_while_over_quota(self):
        facts = under_test.Facts(
            ticket="SERVER-1",
            team="DevProd Build",
            over_quota=True,
            exempt_automation=True,
        )
        finding = under_test.decide(facts)
        self.assertIs(finding.verdict, under_test.Verdict.PASS)
        self.assertEqual(finding.rule, "exempt-automation")

    def test_no_team_wins_over_the_exemption(self):
        # A ticket without a team is flagged for a human first.
        facts = under_test.Facts(ticket="SERVER-1", team=None, exempt_automation=True)
        finding = under_test.decide(facts)
        self.assertIs(finding.verdict, under_test.Verdict.UNRESOLVED)
        self.assertEqual(finding.rule, "no-team")


AUTOMATION_APP = "auto-revert-app[bot]"


def _jira_issue():
    issue = MagicMock()
    issue.key = "SERVER-1"
    issue.fields.labels = []
    issue.fields.customfield_28352 = None
    issue.fields.created = "2026-01-01T00:00:00Z"
    issue.fields.assignee = None
    issue.fields.issuelinks = []
    return issue


class TestGatherAutomation(unittest.TestCase):
    """The pull request's author alone decides, and the quota lookup is skipped."""

    APPS = frozenset({"mongo-pr-bot[bot]", "auto-revert-app[bot]"})

    def _gather(self, pr_author):
        jira_client = MagicMock()
        jira_client.get_issues.return_value = [_jira_issue()]
        config = MagicMock()
        config.notifications = [MagicMock()]
        config.get_team_thresholds.return_value = MagicMock()
        return under_test.gather(
            "SERVER-1",
            jira_client,
            config,
            exceptions=frozenset(),
            teams_exempt=frozenset(),
            automation_apps=self.APPS,
            pr_author=pr_author,
        )

    def test_the_profiling_app_is_exempt(self):
        facts = self._gather("mongo-pr-bot[bot]")
        self.assertTrue(facts.exempt_automation)
        self.assertIsNone(facts.hot_count)

    def test_the_revert_app_is_exempt(self):
        facts = self._gather("auto-revert-app[bot]")
        self.assertTrue(facts.exempt_automation)
        self.assertIsNone(facts.hot_count)

    def test_the_quota_lookup_is_skipped_for_an_automation_pr(self):
        jira_client = MagicMock()
        jira_client.get_issues.return_value = [_jira_issue()]
        config = MagicMock()
        config.notifications = [MagicMock()]
        config.get_team_thresholds.return_value = MagicMock()
        under_test.gather(
            "SERVER-1",
            jira_client,
            config,
            exceptions=frozenset(),
            teams_exempt=frozenset(),
            automation_apps=self.APPS,
            pr_author="auto-revert-app[bot]",
        )
        # Once for the ticket itself; a quota lookup would add one per scope.
        self.assertEqual(jira_client.get_issues.call_count, 1)

    def test_a_different_app_is_not_exempt(self):
        facts = self._gather("someone-else[bot]")
        self.assertFalse(facts.exempt_automation)

    def test_a_commit_email_is_not_an_exemption(self):
        # What the gate matched on before; an email is whatever the committer typed.
        facts = self._gather("230616009+mongo-pr-bot[bot]@users.noreply.github.com")
        self.assertFalse(facts.exempt_automation)

    def test_no_pull_request_author_is_not_exempt(self):
        facts = self._gather(None)
        self.assertFalse(facts.exempt_automation)

    def test_the_app_match_ignores_case(self):
        facts = self._gather("Auto-Revert-App[BOT]")
        self.assertTrue(facts.exempt_automation)

    def test_an_unassigned_team_goes_to_a_human(self):
        # The exemption lifts the quota for the team the ticket names; an
        # unassigned ticket has none, so it surfaces as no-team instead of
        # passing silently.
        facts = self._gather(AUTOMATION_APP)
        self.assertIsNone(facts.team)
        self.assertTrue(facts.exempt_automation)
        finding = under_test.decide(facts)
        self.assertIs(finding.verdict, under_test.Verdict.UNRESOLVED)
        self.assertEqual(finding.rule, "no-team")


class TestAutomationApps(unittest.TestCase):
    """The exempt apps come from the checked-in list."""

    def test_the_list_is_read_from_the_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "automations:\n"
                "  - app: mongo-pr-bot[bot]\n"
                "    reason: profiling data refreshes, sls-proto version bumps\n"
                "  - app: auto-revert-app[bot]\n"
                "    reason: buildbaron auto-reverts\n"
                "teams: []\n"
                "exceptions: []\n",
                encoding="utf-8",
            )
            self.assertEqual(
                under_test.automation_apps(str(path)),
                {"mongo-pr-bot[bot]", "auto-revert-app[bot]"},
            )

    def test_a_non_mapping_document_exempts_nobody(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("- just a list\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.automation_apps(str(path)), frozenset())

    def test_a_string_instead_of_a_list_exempts_nobody(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("automations: mongo-pr-bot[bot]\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.automation_apps(str(path)), frozenset())

    def test_an_entry_without_an_app_exempts_nobody(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "automations:\n  - reason: profiling data refreshes\n", encoding="utf-8"
            )
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.automation_apps(str(path)), frozenset())

    def test_a_commit_email_exempts_nobody(self):
        """The key the gate matched on before the app identity replaced it."""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "automations:\n  - author: mongo-pr-bot@10gen.com\n    reason: old shape\n",
                encoding="utf-8",
            )
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.automation_apps(str(path)), frozenset())

    def test_no_automations_key_is_not_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text("exceptions: []\n", encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(under_test.automation_apps(str(path)), frozenset())


class TestReadSubject(unittest.TestCase):
    """The subject comes from one git read of the commit."""

    def test_reads_the_subject(self):
        completed = MagicMock(stdout="SERVER-1 Update profiling data (#123)\n")
        with patch.object(under_test.subprocess, "run", return_value=completed) as mock_run:
            self.assertEqual(under_test.read_subject(), "SERVER-1 Update profiling data (#123)")
        mock_run.assert_called_once_with(
            ["git", "log", "-1", "--pretty=%s"],
            capture_output=True,
            text=True,
            check=True,
        )

    def test_passes_the_revision_through(self):
        completed = MagicMock(stdout="SERVER-1 Update profiling data (#123)\n")
        with patch.object(under_test.subprocess, "run", return_value=completed) as mock_run:
            under_test.read_subject("abc123")
        self.assertEqual(mock_run.call_args.args[0], ["git", "log", "-1", "--pretty=%s", "abc123"])

    def test_a_git_failure_leaves_nothing_to_decide_on(self):
        with patch.object(
            under_test.subprocess,
            "run",
            side_effect=under_test.subprocess.CalledProcessError(128, "git"),
        ):
            self.assertEqual(under_test.read_subject(), "")

    def test_a_blank_subject_is_empty(self):
        completed = MagicMock(stdout="\n")
        with patch.object(under_test.subprocess, "run", return_value=completed):
            self.assertEqual(under_test.read_subject(), "")


class TestMainWiresTheAppIn(unittest.TestCase):
    """main() hands the exempt apps and the pull request author to evaluate()."""

    PR_RUN = {"requester": "github_pr", "pr_number": "123", "github_token": "tok"}

    def setUp(self):
        for name, value in (
            ("CodeLockdownConfig", MagicMock()),
            ("JiraClient", MagicMock()),
            ("JiraAuth", MagicMock()),
            ("approved_emails", frozenset()),
            ("enable_logging", MagicMock()),
            ("evaluate", (under_test.FAILED, None)),
            ("squash_headline", None),
            ("read_subject", "SERVER-1 Update profiling data (#123)"),
            ("pull_request_author", None),
        ):
            patcher = (
                patch.object(under_test, name, return_value=value)
                if name
                in (
                    "approved_emails",
                    "evaluate",
                    "squash_headline",
                    "read_subject",
                    "pull_request_author",
                )
                else patch.object(under_test, name, value)
            )
            patcher.start()
            self.addCleanup(patcher.stop)

    @staticmethod
    def run_main(**kwargs):
        """main() prints the audit; keep it out of the test output."""
        with contextlib.redirect_stdout(io.StringIO()):
            return under_test.main(**kwargs)

    def test_the_app_and_the_list_reach_evaluate(self):
        with patch.object(
            under_test, "automation_apps", return_value=frozenset({AUTOMATION_APP})
        ) as mock_apps:
            with patch.object(
                under_test, "pull_request_author", return_value=AUTOMATION_APP
            ) as mock_author:
                with patch.object(
                    under_test, "evaluate", return_value=(under_test.FAILED, None)
                ) as mock_evaluate:
                    self.run_main(
                        commit_message="SERVER-1 Update profiling data (#123)", **self.PR_RUN
                    )

        mock_apps.assert_called_once_with()
        mock_author.assert_called_once_with("123", "tok", "10gen", "mongo")
        self.assertEqual(
            mock_evaluate.call_args.kwargs["automation_apps"], frozenset({AUTOMATION_APP})
        )
        self.assertEqual(mock_evaluate.call_args.kwargs["pr_author"], AUTOMATION_APP)

    def test_a_merge_queue_run_reads_no_pull_request_author(self):
        with patch.object(under_test, "pull_request_author") as mock_author:
            with patch.object(
                under_test, "evaluate", return_value=(under_test.FAILED, None)
            ) as mock_evaluate:
                self.run_main(
                    commit_message="SERVER-1 Update profiling data (#123)",
                    requester="github_merge_queue",
                )
        mock_author.assert_not_called()
        self.assertIsNone(mock_evaluate.call_args.kwargs["pr_author"])

    def test_no_automations_configured_exempts_nobody(self):
        with patch.object(under_test, "automation_apps", return_value=frozenset()):
            with patch.object(
                under_test, "evaluate", return_value=(under_test.FAILED, None)
            ) as mock_evaluate:
                self.run_main(commit_message="SERVER-1 Update profiling data (#123)", **self.PR_RUN)

        self.assertEqual(mock_evaluate.call_args.kwargs["automation_apps"], frozenset())


class TestSquashHeadline(unittest.TestCase):
    """The squash headline is the first line; anything that fails is None."""

    def _stub_api(self, message):
        module = MagicMock()
        module.get_non_merge_queue_squashed_commits.return_value = [MagicMock(message=message)]
        return module

    def test_returns_the_first_line_of_the_squash_message(self):
        module = MagicMock()
        module.get_non_merge_queue_squashed_commits.return_value = [
            MagicMock(message="SERVER-1 Real headline (#123)\nBody text")
        ]
        with patch.dict(sys.modules, {"buildscripts.validate_commit_message": module}):
            self.assertEqual(
                under_test.squash_headline("123", "tok", "10gen", "mongo"),
                "SERVER-1 Real headline (#123)",
            )

    def test_passes_the_arguments_to_the_api(self):
        module = MagicMock()
        module.get_non_merge_queue_squashed_commits.return_value = []
        with patch.dict(sys.modules, {"buildscripts.validate_commit_message": module}):
            under_test.squash_headline("123", "tok", "10gen", "mongo")
        module.get_non_merge_queue_squashed_commits.assert_called_once_with(
            "10gen", "mongo", 123, "tok"
        )

    def test_a_fetch_failure_returns_none(self):
        module = MagicMock()
        module.get_non_merge_queue_squashed_commits.side_effect = RuntimeError("rate limited")
        with patch.dict(sys.modules, {"buildscripts.validate_commit_message": module}):
            self.assertIsNone(under_test.squash_headline("123", "tok", "10gen", "mongo"))

    def test_no_token_returns_none_without_touching_the_api(self):
        module = MagicMock()
        with patch.dict(sys.modules, {"buildscripts.validate_commit_message": module}):
            self.assertIsNone(under_test.squash_headline("123", None, "10gen", "mongo"))
        module.get_non_merge_queue_squashed_commits.assert_not_called()


class TestPullRequestAuthor(unittest.TestCase):
    """The app that opened the pull request, read from GitHub."""

    def response(self, payload):
        return MagicMock(json=MagicMock(return_value=payload))

    def test_reads_the_login(self):
        with patch.object(
            under_test.requests,
            "get",
            return_value=self.response({"user": {"login": AUTOMATION_APP}}),
        ) as get:
            self.assertEqual(
                under_test.pull_request_author("123", "tok", "10gen", "mongo"), AUTOMATION_APP
            )
        self.assertEqual(
            get.call_args.args[0], "https://api.github.com/repos/10gen/mongo/pulls/123"
        )

    def test_no_token_reads_nothing(self):
        with patch.object(under_test.requests, "get") as get:
            self.assertIsNone(under_test.pull_request_author("123", None, "10gen", "mongo"))
        get.assert_not_called()

    def test_no_pull_request_reads_nothing(self):
        with patch.object(under_test.requests, "get") as get:
            self.assertIsNone(under_test.pull_request_author(None, "tok", "10gen", "mongo"))
        get.assert_not_called()

    def test_a_missing_login_is_none(self):
        with patch.object(under_test.requests, "get", return_value=self.response({"user": {}})):
            self.assertIsNone(under_test.pull_request_author("123", "tok", "10gen", "mongo"))

    def test_a_failure_exempts_nobody(self):
        output = io.StringIO()
        with patch.object(under_test.requests, "get", side_effect=RuntimeError("github is down")):
            with contextlib.redirect_stdout(output):
                self.assertIsNone(under_test.pull_request_author("123", "tok", "10gen", "mongo"))
        self.assertIn("could not read the pull request author", output.getvalue())


class TestProjectSkip(unittest.TestCase):
    """The gate runs on master, and on any project's merge queue; PRs elsewhere pass.

    Runs use dry_run=False, so an over-quota verdict returns 1 - the tests fail
    if the skip is removed.
    """

    def setUp(self):
        blocked = (
            under_test.Finding(under_test.Verdict.BLOCK, "over-quota", "team over hot quota"),
            MagicMock(),
        )
        mocks = {
            "CodeLockdownConfig": MagicMock(),
            "JiraClient": MagicMock(),
            "JiraAuth": MagicMock(),
            "approved_emails": MagicMock(return_value=frozenset()),
            "enable_logging": MagicMock(),
            "evaluate": MagicMock(return_value=blocked),
            "pull_request_author": MagicMock(return_value=None),
            "read_subject": MagicMock(return_value="SERVER-1 Update profiling data (#123)"),
        }
        for name, mock_value in mocks.items():
            patcher = patch.object(under_test, name, mock_value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.evaluate_mock = mocks["evaluate"]

    @staticmethod
    def run_main(**kwargs):
        """main() prints the audit and the skip line; keep it out of the output."""
        kwargs.setdefault("dry_run", False)
        with contextlib.redirect_stdout(io.StringIO()):
            return under_test.main(**kwargs)

    def test_a_non_master_pr_passes_without_evaluating(self):
        env = {"PROJECT": "mongodb-mongo-v9.0", "REQUESTER": "github_pr"}
        with patch.dict(os.environ, env, clear=False):
            with patch.object(under_test, "evaluate", side_effect=RuntimeError) as mock_evaluate:
                self.assertEqual(self.run_main(), 0)
        mock_evaluate.assert_not_called()

    def test_a_non_master_pr_never_blocks_even_over_quota(self):
        # evaluate returns BLOCK here; the skip happens before it runs.
        env = {"PROJECT": "mongodb-mongo-v9.0", "REQUESTER": "github_pr"}
        with patch.dict(os.environ, env, clear=False):
            self.assertEqual(self.run_main(), 0)

    def test_a_pr_run_decides_on_the_squash_headline(self):
        env = {
            "PROJECT": "mongodb-mongo-master",
            "REQUESTER": "github_pr",
            "PR_NUMBER": "123",
            "GITHUB_TOKEN": "tok",
        }
        with patch.dict(os.environ, env, clear=False):
            with patch.object(
                under_test,
                "squash_headline",
                return_value="SERVER-1 Real headline (#123)",
            ) as mock_headline:
                with patch.object(
                    under_test, "evaluate", return_value=(under_test.FAILED, None)
                ) as mock_evaluate:
                    self.assertEqual(self.run_main(), 0)
        mock_headline.assert_called_once_with("123", "tok", "10gen", "mongo")
        self.assertEqual(mock_evaluate.call_args.args[0], "SERVER-1 Real headline (#123)")

    def test_a_merge_queue_run_never_fetches_the_headline(self):
        env = {"PROJECT": "mongodb-mongo-master", "REQUESTER": "github_merge_queue"}
        with patch.dict(os.environ, env, clear=False):
            with patch.object(under_test, "squash_headline") as mock_headline:
                self.assertEqual(self.run_main(), 1)
        mock_headline.assert_not_called()

    def test_the_fetch_is_skipped_when_the_requester_is_unset(self):
        env = {"PROJECT": "mongodb-mongo-master"}
        with patch.dict(os.environ, env, clear=False):
            os.environ.pop("REQUESTER", None)
            with patch.object(under_test, "squash_headline") as mock_headline:
                self.assertEqual(self.run_main(), 1)
        mock_headline.assert_not_called()

    def test_a_failed_fetch_falls_back_to_the_commit_subject(self):
        env = {"PROJECT": "mongodb-mongo-master", "REQUESTER": "github_pr"}
        with patch.dict(os.environ, env, clear=False):
            with patch.object(under_test, "squash_headline", return_value=None):
                with patch.object(
                    under_test, "evaluate", return_value=(under_test.FAILED, None)
                ) as mock_evaluate:
                    self.assertEqual(self.run_main(), 0)
        self.assertEqual(mock_evaluate.call_args.args[0], "SERVER-1 Update profiling data (#123)")

    def test_a_merge_queue_run_on_a_release_branch_evaluates(self):
        # A project can gain a merge queue later; it should be protected then.
        # Over quota, the merge-queue run is blocked - that is the gate working.
        env = {"PROJECT": "mongodb-mongo-v9.0", "REQUESTER": "github_merge_queue"}
        with patch.dict(os.environ, env, clear=False):
            self.assertEqual(self.run_main(), 1)

    def test_a_merge_queue_run_on_the_master_project_evaluates(self):
        env = {"PROJECT": "mongodb-mongo-master", "REQUESTER": "github_merge_queue"}
        with patch.dict(os.environ, env, clear=False):
            self.assertEqual(self.run_main(), 1)

    def test_a_non_pr_non_merge_requester_on_a_release_branch_evaluates(self):
        # Cron and friends are not the PR surface the skip exists for.
        env = {"PROJECT": "mongodb-mongo-v9.0", "REQUESTER": "cron"}
        with patch.dict(os.environ, env, clear=False):
            self.assertEqual(self.run_main(), 1)

    def test_the_master_project_evaluates(self):
        with patch.dict(os.environ, {"PROJECT": "mongodb-mongo-master"}, clear=False):
            self.assertEqual(self.run_main(), 1)

    def test_an_unset_project_behaves_as_today(self):
        with patch.dict(os.environ, {}, clear=False):
            os.environ.pop("PROJECT", None)
            self.assertEqual(self.run_main(), 1)


class TestEnforceRequested(unittest.TestCase):
    """An unset variable must not quietly turn the gate back into a dry run."""

    def test_unset_enforces(self):
        with patch.dict(os.environ, {}, clear=True):
            self.assertTrue(under_test.enforce_requested())

    def test_false_is_the_dry_run(self):
        with patch.dict(os.environ, {"MERGE_QUEUE_QUOTA_ENFORCE": "false"}):
            self.assertFalse(under_test.enforce_requested())

    def test_anything_else_enforces(self):
        with patch.dict(os.environ, {"MERGE_QUEUE_QUOTA_ENFORCE": "yes"}):
            self.assertTrue(under_test.enforce_requested())


BOT = "svc-auto-approve-bot"
HEAD = "abc123"


def review(user=BOT, body="Approving override from @alice", state="APPROVED", commit=HEAD):
    return {"user": {"login": user}, "body": body, "state": state, "commit_id": commit}


class TestBreakGlassFromReviews(unittest.TestCase):
    """Only the bot's override review, on the commit being merged, counts."""

    def test_the_bots_override_approval_counts(self):
        result = under_test.break_glass_from_reviews([review()], HEAD)
        self.assertTrue(result.approved)
        self.assertEqual(result.by, "alice")

    def test_no_reviews(self):
        self.assertFalse(under_test.break_glass_from_reviews([], HEAD).approved)

    def test_a_person_quoting_the_text_does_not_count(self):
        reviews = [review(user="mallory")]
        self.assertFalse(under_test.break_glass_from_reviews(reviews, HEAD).approved)

    def test_the_bots_other_approvals_do_not_count(self):
        """The bot also approves for CODEOWNERS and backport auto-merge."""
        reviews = [review(body="Approving on behalf of Server Release")]
        self.assertFalse(under_test.break_glass_from_reviews(reviews, HEAD).approved)
        self.assertFalse(under_test.break_glass_from_reviews([review(body="")], HEAD).approved)
        self.assertFalse(under_test.break_glass_from_reviews([review(body=None)], HEAD).approved)

    def test_an_approval_on_an_older_commit_does_not_count(self):
        reviews = [review(commit="old")]
        self.assertFalse(under_test.break_glass_from_reviews(reviews, HEAD).approved)

    def test_a_dismissed_override_does_not_count(self):
        reviews = [review(state="DISMISSED")]
        self.assertFalse(under_test.break_glass_from_reviews(reviews, HEAD).approved)

    def test_the_latest_override_review_decides(self):
        dismissed_last = [review(), review(state="DISMISSED")]
        self.assertFalse(under_test.break_glass_from_reviews(dismissed_last, HEAD).approved)
        approved_last = [review(state="DISMISSED"), review(body="Approving override from @bob")]
        result = under_test.break_glass_from_reviews(approved_last, HEAD)
        self.assertTrue(result.approved)
        self.assertEqual(result.by, "bob")

    def test_a_review_without_a_user_is_skipped(self):
        reviews = [{"user": None, "body": "Approving override from @x", "state": "APPROVED"}]
        self.assertFalse(under_test.break_glass_from_reviews(reviews, HEAD).approved)


class TestBreakGlassDecision(unittest.TestCase):
    def over_quota(self, **overrides):
        return under_test.Facts(ticket="SERVER-1", team="Query", over_quota=True, **overrides)

    def test_an_override_passes_an_over_quota_team(self):
        finding = under_test.decide(self.over_quota(break_glass=True))
        self.assertIs(finding.verdict, under_test.Verdict.PASS)
        self.assertEqual(finding.rule, "break-glass")

    def test_no_override_still_blocks(self):
        self.assertIs(under_test.decide(self.over_quota()).verdict, under_test.Verdict.BLOCK)


class TestSecbugQuota(unittest.TestCase):
    """A team is blocked by any SECBUG past its grace period, counted apart from hot BFs."""

    @staticmethod
    def issue(key, team, hours):
        return under_test.IssueTuple(
            key=key, assigned_team=team, team_assignment_duration_hours=hours
        )

    @staticmethod
    def config(secbug_query="SECBUG QUERY", secbug_threshold=True):
        from buildscripts.monitor_build_status.code_lockdown_config import (
            CodeLockdownConfig,
        )

        thresholds = {
            "hot": {"count": 1, "grace_period_days": 2},
            "cold": {"count": 3, "grace_period_days": 2},
        }
        team = dict(thresholds)
        if secbug_threshold:
            team["secbug"] = {"count": 0, "grace_period_days": 3}
        queries = {"hot": "HOT QUERY", "cold": "COLD QUERY"}
        if secbug_query:
            queries["secbug"] = secbug_query
        return CodeLockdownConfig(
            notifications=[
                {
                    "scopes": [{"name": "master", "jira_queries": queries}],
                    "thresholds": {"overall": thresholds, "group": thresholds, "team": team},
                    "slack": {"overall_scope_tags": [], "message_footer": ""},
                }
            ],
            teams=[{"name": "Query"}],
            groups=[],
        )

    def gather(self, hot, secbugs, config=None):
        def fetch(query, *_):
            return {"HOT QUERY": hot, "SECBUG QUERY": secbugs}[query]

        ticket = _jira_issue()
        ticket.fields.customfield_12751 = "Query"
        jira_client = MagicMock()
        jira_client.get_issues.return_value = [ticket]
        with patch.object(under_test.JiraService, "fetch_issues", side_effect=fetch):
            return under_test.gather(
                "SERVER-1", jira_client, config or self.config(), exceptions=frozenset()
            )

    def test_one_secbug_past_three_days_blocks(self):
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Query", 72)])
        self.assertEqual((facts.secbug_count, facts.secbug_limit), (1, 0))
        self.assertTrue(facts.over_quota)
        self.assertIs(under_test.decide(facts).verdict, under_test.Verdict.BLOCK)

    def test_a_secbug_inside_three_days_does_not_count(self):
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Query", 71)])
        self.assertEqual(facts.secbug_count, 0)
        self.assertFalse(facts.over_quota)

    def test_another_teams_secbug_does_not_count(self):
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Sharding", 500)])
        self.assertEqual(facts.secbug_count, 0)
        self.assertFalse(facts.over_quota)

    def test_secbugs_do_not_change_the_hot_count(self):
        facts = self.gather(
            hot=[self.issue("BF-1", "Query", 100)],
            secbugs=[self.issue("SECBUG-1", "Query", 100)],
        )
        self.assertEqual(facts.hot_count, 1)

    def test_the_audit_names_every_counted_issue(self):
        facts = self.gather(
            hot=[self.issue("BF-1", "Query", 100), self.issue("BF-2", "Query", 10)],
            secbugs=[self.issue("SECBUG-1", "Query", 80), self.issue("SECBUG-2", "Sharding", 80)],
        )
        self.assertEqual(facts.counted, ("BF-1 (100h)", "SECBUG-1 (80h)"))

    def test_hot_quota_still_blocks_on_its_own(self):
        hot = [self.issue("BF-1", "Query", 100), self.issue("BF-2", "Query", 100)]
        facts = self.gather(hot=hot, secbugs=[])
        self.assertEqual(facts.secbug_count, 0)
        self.assertTrue(facts.over_quota)

    def test_no_secbug_query_leaves_the_gate_as_before(self):
        facts = self.gather(
            hot=[self.issue("BF-1", "Query", 100)],
            secbugs=[],
            config=self.config(secbug_query=None),
        )
        self.assertIsNone(facts.secbug_count)
        self.assertFalse(facts.over_quota)

    def test_no_secbug_threshold_leaves_the_gate_as_before(self):
        facts = self.gather(hot=[], secbugs=[], config=self.config(secbug_threshold=False))
        self.assertIsNone(facts.secbug_count)

    def test_a_team_override_changes_the_secbug_limit(self):
        from buildscripts.monitor_build_status.code_lockdown_config import TeamConfig

        config = self.config()
        config.teams = [TeamConfig(name="Query", thresholds={"hot": 1, "cold": 3, "secbug": 1})]
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Query", 100)], config=config)
        self.assertEqual((facts.secbug_count, facts.secbug_limit), (1, 1))
        self.assertFalse(facts.over_quota)

    def test_the_audit_line_shows_the_secbug_count(self):
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Query", 100)])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            under_test.print_audit(under_test.decide(facts), facts)
        self.assertIn("secbug=1/0", output.getvalue())
        self.assertIn("counted   SECBUG-1 (100h)", output.getvalue())
        self.assertIn("SECBUG count to 0 or below", output.getvalue())

    def test_a_team_outside_the_config_is_counted_like_hot(self):
        config = self.config()
        config.teams = []
        facts = self.gather(hot=[], secbugs=[self.issue("SECBUG-1", "Query", 100)], config=config)
        self.assertEqual(facts.secbug_count, 1)
        self.assertTrue(facts.over_quota)

    def test_hot_issues_from_every_scope_are_counted(self):
        config = self.config()
        notification = config.notifications[0]
        second = notification.scopes[0].model_copy(deep=True)
        second.jira_queries.hot = "SECOND HOT QUERY"
        notification.scopes.append(second)
        hot_by_query = {
            "HOT QUERY": [self.issue("BF-1", "Query", 100)],
            "SECOND HOT QUERY": [self.issue("BF-2", "Query", 100)],
            "SECBUG QUERY": [],
        }
        ticket = _jira_issue()
        ticket.fields.customfield_12751 = "Query"
        jira_client = MagicMock()
        jira_client.get_issues.return_value = [ticket]
        with patch.object(
            under_test.JiraService,
            "fetch_issues",
            side_effect=lambda query, *_: hot_by_query[query],
        ):
            facts = under_test.gather("SERVER-1", jira_client, config, exceptions=frozenset())
        self.assertEqual(facts.hot_count, 2)
        self.assertTrue(facts.over_quota)

    def test_the_shipped_config_loads_with_a_secbug_quota(self):
        from buildscripts.monitor_build_status.code_lockdown_config import (
            CodeLockdownConfig,
        )

        config = CodeLockdownConfig.from_yaml_config(under_test.CODE_LOCKDOWN_CONFIG)
        notification = config.notifications[0]
        self.assertTrue(notification.scopes[0].jira_queries.secbug)
        self.assertEqual(notification.thresholds.team.secbug.count, 0)
        self.assertEqual(notification.thresholds.team.secbug.grace_period_days, 3)


class TestEvaluateBreakGlass(unittest.TestCase):
    """The GitHub lookup only runs when the gate would otherwise block."""

    SUBJECT = "SERVER-1 Do a thing (#123)"

    def evaluate(self, facts, lookup):
        with patch.object(under_test, "gather", return_value=facts):
            return under_test.evaluate(
                self.SUBJECT, MagicMock(), MagicMock(), frozenset(), break_glass_lookup=lookup
            )

    @staticmethod
    def blocked_facts():
        return under_test.Facts(ticket="SERVER-1", team="Query", over_quota=True)

    def test_an_override_turns_a_block_into_a_pass(self):
        lookup = MagicMock(return_value=under_test.BreakGlass(approved=True, by="alice"))
        finding, facts = self.evaluate(self.blocked_facts(), lookup)
        lookup.assert_called_once_with(123)
        self.assertIs(finding.verdict, under_test.Verdict.PASS)
        self.assertEqual(finding.rule, "break-glass")
        self.assertEqual(facts.break_glass_by, "alice")

    def test_no_override_stays_blocked(self):
        lookup = MagicMock(return_value=under_test.NO_OVERRIDE)
        finding, _ = self.evaluate(self.blocked_facts(), lookup)
        self.assertIs(finding.verdict, under_test.Verdict.BLOCK)

    def test_no_lookup_when_the_gate_already_passes(self):
        lookup = MagicMock()
        facts = under_test.Facts(ticket="SERVER-1", team="Query", over_quota=False)
        finding, _ = self.evaluate(facts, lookup)
        self.assertIs(finding.verdict, under_test.Verdict.PASS)
        lookup.assert_not_called()

    def test_no_lookup_without_a_pull_request_number(self):
        lookup = MagicMock()
        with patch.object(under_test, "gather", return_value=self.blocked_facts()):
            finding, _ = under_test.evaluate(
                "SERVER-1 Do a thing", MagicMock(), MagicMock(), frozenset(), None, lookup
            )
        self.assertIs(finding.verdict, under_test.Verdict.BLOCK)
        lookup.assert_not_called()

    def test_a_failing_lookup_is_ignored_and_the_block_stands(self):
        lookup = MagicMock(side_effect=RuntimeError("github is down"))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            finding, facts = self.evaluate(self.blocked_facts(), lookup)
        self.assertIs(finding.verdict, under_test.Verdict.BLOCK)
        self.assertFalse(facts.break_glass)
        self.assertIn("break-glass lookup failed, ignoring it", output.getvalue())


class TestFetchBreakGlass(unittest.TestCase):
    def response(self, payload):
        return MagicMock(json=MagicMock(return_value=payload))

    def test_reads_the_head_and_every_page_of_reviews(self):
        full_page = [review(user="someone", body="lgtm")] * 100
        responses = [
            self.response({"head": {"sha": HEAD}}),
            self.response(full_page),
            self.response([review()]),
        ]
        env = {"GITHUB_TOKEN": "t", "GITHUB_ORG": "10gen", "GITHUB_REPO": "mongo"}
        with (
            patch.dict(os.environ, env),
            patch.object(under_test.requests, "get", side_effect=responses) as get,
        ):
            result = under_test.fetch_break_glass(123)
        self.assertTrue(result.approved)
        urls = [call.args[0] for call in get.call_args_list]
        self.assertEqual(urls[0], "https://api.github.com/repos/10gen/mongo/pulls/123")
        self.assertTrue(urls[1].endswith("/pulls/123/reviews"))
        self.assertEqual(get.call_args_list[2].kwargs["params"]["page"], 2)

    def test_a_missing_token_raises(self):
        with patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(RuntimeError):
                under_test.fetch_break_glass(123)


class TestVerdictRecord(unittest.TestCase):
    def test_written_when_the_gate_fails_open(self):
        """The upload step expects the file; a missing one would fail the task."""
        with tempfile.TemporaryDirectory() as tmp:
            path = str(pathlib.Path(tmp) / "verdict.json")
            under_test.write_verdict(path, "SERVER-1 x (#5)", under_test.FAILED, None)
            record = json.loads(pathlib.Path(path).read_text(encoding="utf-8"))
        self.assertEqual(record["pr"], 5)
        self.assertEqual(record["verdict"], "unresolved")
        self.assertIsNone(record["team"])


class TestApprovedEmails(unittest.TestCase):
    def test_parses_the_list(self):
        """The shipped list is validated on first run; here we test the loader."""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "exceptions:\n"
                "  - email: Someone@MongoDB.com\n"
                "    reason: Example\n"
                "  - email: other@mongodb.com\n"
                "    reason: Example\n",
                encoding="utf-8",
            )
            self.assertEqual(
                under_test.approved_emails(str(path)),
                {"someone@mongodb.com", "other@mongodb.com"},  # lower-cased
            )

    def test_malformed_entries_are_ignored(self):
        """A bad row must not take the whole gate down."""
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "exceptions.yml"
            path.write_text(
                "exceptions:\n"
                "  - email: good@mongodb.com\n"
                "  - reason: no email here\n"
                "  - not-a-mapping\n"
                "  - email:\n",
                encoding="utf-8",
            )
            self.assertEqual(under_test.approved_emails(str(path)), {"good@mongodb.com"})


if __name__ == "__main__":
    unittest.main()
