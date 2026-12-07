import contextlib
import io
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from dataclasses import dataclass, field
from unittest import mock

from buildscripts import mongo_version_bump
from buildscripts.mongo_version_bump import (
    Event,
    GitHubRepo,
    RefusedError,
    main,
    parse_mongo_version_file,
    plan_bumps,
)


def _version_file(version: str) -> str:
    return (
        "# Default Mongo Version if a version is not specified.\n"
        f"common --define=MONGO_VERSION={version}\n"
    )


@dataclass
class FakeRepo:
    versions: dict[str, str] = field(default_factory=dict)
    tag_names: list[str] = field(default_factory=list)
    # branch -> tags reachable from it
    reachable: dict[str, set[str]] = field(default_factory=dict)
    # branch -> raw version file contents, for branches whose file is unusual
    raw_files: dict[str, str] = field(default_factory=dict)
    # branches that exist without a version file
    bare_branches: list[str] = field(default_factory=list)
    contains_calls: list[str] = field(default_factory=list)

    def version_file(self, branch: str) -> str | None:
        if branch in self.raw_files:
            return self.raw_files[branch]
        version = self.versions.get(branch)
        return None if version is None else _version_file(version)

    def dsc_branches(self) -> list[str]:
        names = [*self.versions, *self.raw_files, *self.bare_branches]
        # Like the GitHub API: alphabetical, so dsc-release-10 sorts before dsc-release-9.
        return sorted(name for name in names if name.startswith("dsc-release-"))

    def tags(self) -> list[str]:
        return self.tag_names

    def branch_contains(self, branch: str, tag: str) -> bool:
        self.contains_calls.append(branch)
        return tag in self.reachable.get(branch, set())


def _tag(name: str) -> Event:
    return Event(name="push", ref_type="tag", ref_name=name, created=True)


def _created_branch(name: str) -> Event:
    return Event(name="push", ref_type="branch", ref_name=name, created=True)


def _dispatch(branch: str) -> Event:
    return Event(
        name="workflow_dispatch", ref_type="branch", ref_name="master", dispatch_branch=branch
    )


def _bumps(event: Event, repo: FakeRepo) -> list[tuple[str, str, str]]:
    """(branch, current, new) for each planned bump."""
    return [(t.branch, t.current_version, t.new_version) for t in plan_bumps(event, repo).targets]


class ParseMongoVersionFileTest(unittest.TestCase):
    def test_reads_the_define_line(self) -> None:
        self.assertEqual(parse_mongo_version_file(_version_file("9.1.0-rc1025")), "9.1.0-rc1025")

    def test_missing_line_is_refused(self) -> None:
        with self.assertRaises(RefusedError):
            parse_mongo_version_file("# nothing here\n")

    def test_trailing_whitespace_is_ignored(self) -> None:
        for line_end in (" \n", "\t\n", "\r\n"):
            with self.subTest(line_end=line_end):
                text = f"common --define=MONGO_VERSION=9.1.0{line_end}"
                self.assertEqual(parse_mongo_version_file(text), "9.1.0")


class GaTagTest(unittest.TestCase):
    def test_bumps_the_patch_on_staging_from_major_7(self) -> None:
        for release, branch, new_version in (
            ("6.0.5", "v6.0", "6.0.6"),
            ("7.0.5", "v7.0-staging", "7.0.6"),
            ("8.0.5", "v8.0-staging", "8.0.6"),
            ("10.0.5", "v10.0-staging", "10.0.6"),
        ):
            with self.subTest(release=release):
                repo = FakeRepo(versions={branch: release})
                self.assertEqual(
                    _bumps(_tag(f"r{release}"), repo), [(branch, release, new_version)]
                )

    def test_current_pre_release_suffix_compares_by_release_only(self) -> None:
        repo = FakeRepo(versions={"v8.0-staging": "8.0.28-rc0"})
        self.assertEqual(_bumps(_tag("r8.0.27"), repo), [])
        self.assertEqual(_bumps(_tag("r8.0.28"), repo), [("v8.0-staging", "8.0.28-rc0", "8.0.29")])

    def test_already_at_target_is_a_noop(self) -> None:
        repo = FakeRepo(versions={"v9.0-staging": "9.0.11"})
        self.assertEqual(_bumps(_tag("r9.0.10"), repo), [])

    def test_refuses_to_move_backwards(self) -> None:
        repo = FakeRepo(versions={"v9.0-staging": "9.0.12"})
        with self.assertRaises(RefusedError):
            plan_bumps(_tag("r9.0.10"), repo)

    def test_missing_version_file_is_refused(self) -> None:
        with self.assertRaises(RefusedError):
            plan_bumps(_tag("r9.0.10"), FakeRepo())


class NonReleaseTagTest(unittest.TestCase):
    def test_pre_release_and_lookalike_tags_are_skipped(self) -> None:
        repo = FakeRepo(versions={"v8.0-staging": "8.0.10", "v9.0-staging": "9.0.10"})
        for tag in (
            "r9.0.10-rc0",
            "r9.2.0-alpha0",
            "r9.1.0-rc999",
            "r9.0.10-hotfix",
            "r٨.٠.١٠",
            "r9.0.10\n",
        ):
            with self.subTest(tag=tag):
                plan = plan_bumps(_tag(tag), repo)
                self.assertEqual(plan.targets, [])
                self.assertIn("skipping tag", plan.notices[0])


class HotfixBranchTest(unittest.TestCase):
    def test_creation_bumps_to_the_version_in_the_branch_name(self) -> None:
        repo = FakeRepo(versions={"v9.0.11-hotfix": "9.0.10"})
        self.assertEqual(
            _bumps(_created_branch("v9.0.11-hotfix"), repo),
            [("v9.0.11-hotfix", "9.0.10", "9.0.11")],
        )

    def test_dispatch_bumps_an_existing_branch(self) -> None:
        repo = FakeRepo(versions={"v9.0.10-hotfix": "9.0.9"})
        self.assertEqual(
            _bumps(_dispatch("v9.0.10-hotfix"), repo), [("v9.0.10-hotfix", "9.0.9", "9.0.10")]
        )

    def test_already_bumped_is_a_noop(self) -> None:
        repo = FakeRepo(versions={"v9.0.9-hotfix": "9.0.9"})
        self.assertEqual(_bumps(_created_branch("v9.0.9-hotfix"), repo), [])

    def test_pre_release_suffix_of_the_same_release_is_replaced(self) -> None:
        repo = FakeRepo(versions={"v9.0.11-hotfix": "9.0.11-rc0"})
        self.assertEqual(
            _bumps(_created_branch("v9.0.11-hotfix"), repo),
            [("v9.0.11-hotfix", "9.0.11-rc0", "9.0.11")],
        )

    def test_refuses_to_move_backwards(self) -> None:
        for current in ("9.0.12", "9.0.12-rc0"):
            with self.subTest(current=current):
                repo = FakeRepo(versions={"v9.0.11-hotfix": current})
                with self.assertRaises(RefusedError):
                    plan_bumps(_created_branch("v9.0.11-hotfix"), repo)

    def test_lookalike_branches_are_skipped(self) -> None:
        for branch in (
            "7.0.48-hotfix-splunk",
            "v8.0.22-hotfix-backup",
            "DEVPROD-1-v7.0.34-hotfix",
            "v6.0.21-rc0-hotfix",
            "v9.0-hotfix",
            "v٩.٠.١١-hotfix",
            "v9.0.11-hotfix\n",
        ):
            with self.subTest(branch=branch):
                plan = plan_bumps(_created_branch(branch), FakeRepo(versions={branch: "7.0.0"}))
                self.assertEqual(plan.targets, [])
                self.assertIn("not a hotfix or DSC release branch", plan.notices[0])


class DscBranchCreationTest(unittest.TestCase):
    TAGS = [
        "r9.0.0-rc1020",
        "r9.1.0-rc1024",
        "r9.1.0-rc1025",
        "r9.1.0-rc3",
        "r9.0.10",
        "r8.3.0-rc1004",
    ]

    def _bumps(self, branch: str, version: str) -> list[tuple[str, str, str]]:
        repo = FakeRepo(versions={branch: version}, tag_names=self.TAGS)
        return _bumps(_created_branch(branch), repo)

    def test_bumps_to_the_next_dsc_rc_on_the_branch_release(self) -> None:
        self.assertEqual(
            self._bumps("dsc-release-10", "9.1.0"), [("dsc-release-10", "9.1.0", "9.1.0-rc1026")]
        )

    def test_rc_counter_continues_across_releases(self) -> None:
        self.assertEqual(
            self._bumps("dsc-release-11", "9.2.0"), [("dsc-release-11", "9.2.0", "9.2.0-rc1026")]
        )

    def test_counter_starts_at_the_first_dsc_rc(self) -> None:
        repo = FakeRepo(versions={"dsc-release-1": "9.0.0"}, tag_names=["r9.0.0-rc1000"])
        self.assertEqual(
            _bumps(_created_branch("dsc-release-1"), repo),
            [("dsc-release-1", "9.0.0", "9.0.0-rc1001")],
        )

    def test_already_at_next_rc_is_a_noop(self) -> None:
        self.assertEqual(self._bumps("dsc-release-10", "9.1.0-rc1026"), [])

    def test_refuses_when_branch_is_ahead_of_the_next_rc(self) -> None:
        with self.assertRaises(RefusedError):
            self._bumps("dsc-release-10", "9.1.0-rc1030")

    def test_non_dsc_suffix_counts_as_unstamped(self) -> None:
        self.assertEqual(
            self._bumps("dsc-release-10", "9.1.0-rc1030-foo"),
            [("dsc-release-10", "9.1.0-rc1030-foo", "9.1.0-rc1026")],
        )

    def test_no_dsc_tags_is_refused(self) -> None:
        tags = ["r9.0.10", "r9.1.0-rc3", "r9.1.0-rc999"]
        repo = FakeRepo(versions={"dsc-release-10": "9.1.0"}, tag_names=tags)
        with self.assertRaises(RefusedError):
            plan_bumps(_created_branch("dsc-release-10"), repo)

    def test_lookalike_branches_are_skipped(self) -> None:
        for branch in (
            "dsc-release-4-update-sls-commit",
            "dsc-release-1-test",
            "GWlodarek/dsc-release-2-x",
            "dsc-release-١٠",
            "dsc-release-10\n",
        ):
            with self.subTest(branch=branch):
                repo = FakeRepo(versions={branch: "9.1.0"}, tag_names=self.TAGS)
                plan = plan_bumps(_created_branch(branch), repo)
                self.assertEqual(plan.targets, [])
                self.assertIn("not a hotfix or DSC release branch", plan.notices[0])


class UnusableVersionFileTest(unittest.TestCase):
    def test_branch_creation_is_refused(self) -> None:
        for branch in ("v9.0.11-hotfix", "dsc-release-10"):
            for raw, reason in (
                (None, "does not exist"),
                ("# no define line\n", "no MONGO_VERSION line"),
                (_version_file("garbage"), "could not parse"),
            ):
                with self.subTest(branch=branch, reason=reason):
                    repo = FakeRepo(
                        raw_files={} if raw is None else {branch: raw},
                        tag_names=["r9.1.0-rc1025"],
                    )
                    with self.assertRaisesRegex(RefusedError, reason):
                        plan_bumps(_created_branch(branch), repo)


class DscTagTest(unittest.TestCase):
    def test_bumps_the_branch_the_tag_was_cut_from(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-8": "9.1.0", "dsc-release-9": "9.1.0-rc1025"},
            reachable={"dsc-release-9": {"r9.1.0-rc1025"}},
        )
        plan = plan_bumps(_tag("r9.1.0-rc1025"), repo)
        self.assertEqual(
            [(t.branch, t.new_version) for t in plan.targets], [("dsc-release-9", "9.1.0-rc1026")]
        )
        self.assertFalse(any("no dsc-release branch" in notice for notice in plan.notices))

    def test_first_dsc_rc_is_a_dsc_release(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-1": "9.0.0-rc1000"},
            reachable={"dsc-release-1": {"r9.0.0-rc1000"}},
        )
        self.assertEqual(
            _bumps(_tag("r9.0.0-rc1000"), repo), [("dsc-release-1", "9.0.0-rc1000", "9.0.0-rc1001")]
        )

    def test_also_bumps_another_train_stamped_with_the_released_version(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-9": "9.1.0-rc1026", "dsc-release-10": "9.1.0-rc1026"},
            reachable={"dsc-release-10": {"r9.1.0-rc1026"}},
        )
        self.assertEqual(
            _bumps(_tag("r9.1.0-rc1026"), repo),
            [
                ("dsc-release-9", "9.1.0-rc1026", "9.1.0-rc1027"),
                ("dsc-release-10", "9.1.0-rc1026", "9.1.0-rc1027"),
            ],
        )

    def test_older_train_released_out_of_order_skips_rcs_already_tagged(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-8": "9.1.0-rc1025", "dsc-release-9": "9.1.0-rc1027"},
            tag_names=["r9.1.0-rc1025", "r9.1.0-rc1026", "r9.1.0-rc0"],
            reachable={"dsc-release-8": {"r9.1.0-rc1025"}},
        )
        self.assertEqual(
            _bumps(_tag("r9.1.0-rc1025"), repo), [("dsc-release-8", "9.1.0-rc1025", "9.1.0-rc1027")]
        )

    def test_containing_branch_with_unstamped_version_is_bumped(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-8": "9.1.0"},
            reachable={"dsc-release-8": {"r9.1.0-rc1024"}},
        )
        self.assertEqual(
            _bumps(_tag("r9.1.0-rc1024"), repo), [("dsc-release-8", "9.1.0", "9.1.0-rc1025")]
        )

    def test_trains_on_another_release_are_not_bumped_by_an_older_tag(self) -> None:
        # Every train cut from master contains old tags such as r8.3.0-rc1004.
        both = {"r8.3.0-rc1004", "r9.1.0-rc1025"}
        repo = FakeRepo(
            versions={"dsc-release-9": "9.1.0-rc1025", "dsc-release-10": "9.2.0"},
            reachable={"dsc-release-9": both, "dsc-release-10": both},
        )
        self.assertEqual(_bumps(_tag("r8.3.0-rc1004"), repo), [])
        self.assertEqual(repo.contains_calls, [])
        self.assertEqual(
            _bumps(_tag("r9.1.0-rc1025"), repo), [("dsc-release-9", "9.1.0-rc1025", "9.1.0-rc1026")]
        )

    def test_trains_already_past_the_next_rc_are_skipped(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-9": "9.1.0-rc1026", "dsc-release-10": "9.1.0-rc1027"},
            reachable={"dsc-release-9": {"r9.1.0-rc1025"}, "dsc-release-10": {"r9.1.0-rc1025"}},
        )
        plan = plan_bumps(_tag("r9.1.0-rc1025"), repo)
        self.assertEqual(plan.targets, [])
        self.assertIn("dsc-release-10 is already past 9.1.0-rc1026", plan.notices)

    def test_trains_without_a_usable_version_file_are_skipped(self) -> None:
        unusable = ["dsc-release-1", "dsc-release-3", "dsc-release-5"]
        repo = FakeRepo(
            versions={"dsc-release-9": "9.1.0-rc1025"},
            raw_files={
                "dsc-release-3": "# no define line\n",
                "dsc-release-5": _version_file("foo"),
            },
            bare_branches=["dsc-release-1"],
            reachable={branch: {"r9.1.0-rc1025"} for branch in [*unusable, "dsc-release-9"]},
        )
        plan = plan_bumps(_tag("r9.1.0-rc1025"), repo)
        self.assertEqual(
            [(t.branch, t.new_version) for t in plan.targets], [("dsc-release-9", "9.1.0-rc1026")]
        )
        for branch in unusable:
            self.assertIn(f"skipping {branch}: no usable MONGO_VERSION", "\n".join(plan.notices))

    def test_lookalike_branches_are_ignored(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-4-update-sls-commit": "9.1.0-rc1026"},
            reachable={"dsc-release-4-update-sls-commit": {"r9.1.0-rc1026"}},
        )
        plan = plan_bumps(_tag("r9.1.0-rc1026"), repo)
        self.assertEqual(plan.targets, [])
        self.assertIn("no dsc-release branch", plan.notices[0])


class EventFilterTest(unittest.TestCase):
    def test_pushes_to_an_existing_branch_are_skipped(self) -> None:
        repo = FakeRepo(versions={"v9.0.11-hotfix": "9.0.10"})
        event = Event(name="push", ref_type="branch", ref_name="v9.0.11-hotfix", created=False)
        plan = plan_bumps(event, repo)
        self.assertEqual(plan.targets, [])
        self.assertIn("only branch creation", plan.notices[0])

    def test_dispatch_requires_a_branch(self) -> None:
        with self.assertRaises(RefusedError):
            plan_bumps(_dispatch(""), FakeRepo())

    def test_dispatch_of_another_kind_of_branch_is_refused(self) -> None:
        for branch in ("v9.0.10-hotfx", "v9.0-staging", "dsc-release-1-test"):
            with self.subTest(branch=branch):
                with self.assertRaises(RefusedError):
                    plan_bumps(_dispatch(branch), FakeRepo(versions={branch: "9.0.9"}))


def _cli(*args: str, repo: str = "10gen/mongo") -> list[str]:
    return ["--repo", repo, *args]


def _tag_cli(tag: str, **kwargs: str) -> list[str]:
    return _cli("--event-name=push", "--ref-type=tag", f"--ref-name={tag}", **kwargs)


def _branch_cli(branch: str, *, created: bool) -> list[str]:
    flags = ("--event-name=push", "--ref-type=branch", f"--ref-name={branch}")
    return _cli(*flags, f"--created={'true' if created else 'false'}")


def _dispatch_cli(branch: str) -> list[str]:
    flags = ("--event-name=workflow_dispatch", "--ref-type=branch", "--ref-name=master")
    return _cli(*flags, f"--dispatch-branch={branch}")


class MainTest(unittest.TestCase):
    def _run(self, args: list[str], repo: object) -> tuple[int, str, str]:
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = main(args, repo=repo)
        return code, stdout.getvalue(), stderr.getvalue()

    def _targets(self, args: list[str], repo: object) -> list[dict[str, str]]:
        code, out, _ = self._run(args, repo)
        self.assertEqual(code, 0)
        # The workflow writes this line to $GITHUB_OUTPUT, which takes one line per value.
        self.assertEqual(out.count("\n"), 1)
        self.assertTrue(out.endswith("\n"))
        return json.loads(out)

    def test_prints_hotfix_target_as_json(self) -> None:
        repo = FakeRepo(versions={"v9.0.11-hotfix": "9.0.10"})
        self.assertEqual(
            self._targets(_branch_cli("v9.0.11-hotfix", created=True), repo),
            [
                {
                    "branch": "v9.0.11-hotfix",
                    "jira_branch": "v9.0.11-hotfix",
                    "current_version": "9.0.10",
                    "new_version": "9.0.11",
                    "trigger": "creation of branch `v9.0.11-hotfix`",
                    "jira_summary": "Bump MONGO_VERSION to 9.0.11 on v9.0.11-hotfix",
                    "pr_branch": "auto/update-mongo-version-v9.0.11-hotfix-9.0.11",
                    "request_backport": "false",
                    "backport_ticket_expected": "false",
                    "auto_merge_expected": "true",
                }
            ],
        )

    def test_prints_ga_staging_target_as_json(self) -> None:
        repo = FakeRepo(versions={"v9.0-staging": "9.0.10"})
        self.assertEqual(
            self._targets(_tag_cli("r9.0.10"), repo),
            [
                {
                    "branch": "v9.0-staging",
                    "jira_branch": "v9.0",
                    "current_version": "9.0.10",
                    "new_version": "9.0.11",
                    "trigger": "tag `r9.0.10`",
                    "jira_summary": "Bump MONGO_VERSION to 9.0.11",
                    "pr_branch": "auto/update-mongo-version-9.0.11",
                    "request_backport": "true",
                    "backport_ticket_expected": "true",
                    "auto_merge_expected": "true",
                }
            ],
        )

    def test_prints_ga_bare_branch_target_as_json(self) -> None:
        repo = FakeRepo(versions={"v6.0": "6.0.27"})
        self.assertEqual(
            self._targets(_tag_cli("r6.0.27"), repo),
            [
                {
                    "branch": "v6.0",
                    "jira_branch": "v6.0",
                    "current_version": "6.0.27",
                    "new_version": "6.0.28",
                    "trigger": "tag `r6.0.27`",
                    "jira_summary": "Bump MONGO_VERSION to 6.0.28",
                    "pr_branch": "auto/update-mongo-version-6.0.28",
                    "request_backport": "true",
                    "backport_ticket_expected": "false",
                    "auto_merge_expected": "false",
                }
            ],
        )

    def test_prints_dsc_target_as_json(self) -> None:
        repo = FakeRepo(
            versions={"dsc-release-9": "9.1.0-rc1025"},
            reachable={"dsc-release-9": {"r9.1.0-rc1025"}},
        )
        self.assertEqual(
            self._targets(_tag_cli("r9.1.0-rc1025"), repo),
            [
                {
                    "branch": "dsc-release-9",
                    "jira_branch": "dsc-release-9",
                    "current_version": "9.1.0-rc1025",
                    "new_version": "9.1.0-rc1026",
                    "trigger": "tag `r9.1.0-rc1025`",
                    "jira_summary": "Bump MONGO_VERSION to 9.1.0-rc1026 on dsc-release-9",
                    "pr_branch": "auto/update-mongo-version-dsc-release-9-9.1.0-rc1026",
                    "request_backport": "false",
                    "backport_ticket_expected": "false",
                    "auto_merge_expected": "true",
                }
            ],
        )

    def test_push_to_an_existing_branch_prints_an_empty_list(self) -> None:
        repo = FakeRepo(versions={"v9.0.11-hotfix": "9.0.10"})
        code, out, stderr = self._run(_branch_cli("v9.0.11-hotfix", created=False), repo)
        # The workflow skips the update job only on this exact value.
        self.assertEqual((code, out), (0, "[]\n"))
        self.assertIn("::notice::", stderr)

    def test_dispatch_names_the_dispatch_as_the_trigger(self) -> None:
        repo = FakeRepo(versions={"v9.0.10-hotfix": "9.0.9"})
        [target] = self._targets(_dispatch_cli("v9.0.10-hotfix"), repo)
        self.assertEqual(target["trigger"], "manual dispatch for `v9.0.10-hotfix`")

    def test_refusal_exits_nonzero(self) -> None:
        repo = FakeRepo(versions={"v9.0-staging": "9.0.12"})
        code, out, stderr = self._run(_tag_cli("r9.0.10"), repo)
        self.assertEqual((code, out), (1, ""))
        self.assertIn("::error::refusing to move MONGO_VERSION", stderr)

    def test_github_api_failure_reports_gh_stderr(self) -> None:
        repo = mock.create_autospec(GitHubRepo, instance=True)
        repo.version_file.side_effect = subprocess.CalledProcessError(
            1, ["gh", "api"], stderr="gh: API rate limit exceeded (HTTP 403)\n"
        )
        code, out, stderr = self._run(_tag_cli("r9.0.10"), repo)
        self.assertEqual((code, out), (1, ""))
        self.assertIn("::error::GitHub API call failed: gh: API rate limit exceeded", stderr)

    def test_messages_cannot_inject_workflow_commands(self) -> None:
        code, _, stderr = self._run(_dispatch_cli("foo\n::warning::injected\r%"), FakeRepo())
        self.assertEqual(code, 1)
        self.assertEqual(len(stderr.splitlines()), 1)
        self.assertIn("foo%0A::warning::injected%0D%25", stderr)

    def test_queries_the_repo_given_by_repo(self) -> None:
        with mock.patch.object(mongo_version_bump, "GitHubRepo") as github_repo:
            github_repo.return_value = FakeRepo(versions={"v9.0-staging": "9.0.10"})
            self.assertEqual(self._run(_tag_cli("r9.0.10", repo="owner/name"), None)[0], 0)
        github_repo.assert_called_once_with("owner/name")

    def test_repo_is_required(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            main(["--event-name=push", "--ref-type=tag", "--ref-name=r9.0.10"])


class StandaloneTest(unittest.TestCase):
    def test_runs_without_the_rest_of_the_repo(self) -> None:
        # The workflow checks out only this file.
        with tempfile.TemporaryDirectory() as tmp:
            script = shutil.copy(mongo_version_bump.__file__, tmp)
            result = subprocess.run(
                [sys.executable, "-I", script, "--help"], capture_output=True, text=True, cwd=tmp
            )
        self.assertEqual(result.returncode, 0, result.stderr)


def _completed(stdout: str) -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args=[], returncode=0, stdout=stdout, stderr="")


class GitHubRepoTest(unittest.TestCase):
    def setUp(self) -> None:
        patcher = mock.patch("buildscripts.mongo_version_bump.subprocess.run")
        self.run = patcher.start()
        self.addCleanup(patcher.stop)
        self.repo = GitHubRepo("10gen/mongo")

    def _argv(self) -> list[str]:
        return self.run.call_args.args[0]

    def test_dsc_branches_strips_the_ref_namespace(self) -> None:
        self.run.return_value = _completed("refs/heads/dsc-release-1\nrefs/heads/dsc-release-10\n")
        self.assertEqual(self.repo.dsc_branches(), ["dsc-release-1", "dsc-release-10"])
        self.assertIn("repos/10gen/mongo/git/matching-refs/heads/dsc-release-", self._argv())
        self.assertIn("--paginate", self._argv())

    def test_tags_strips_the_ref_namespace(self) -> None:
        self.run.return_value = _completed("refs/tags/r9.0.10\nrefs/tags/r9.1.0-rc1025\n")
        self.assertEqual(self.repo.tags(), ["r9.0.10", "r9.1.0-rc1025"])
        self.assertIn("repos/10gen/mongo/git/matching-refs/tags/r", self._argv())

    def test_version_file_returns_raw_contents(self) -> None:
        self.run.return_value = _completed(_version_file("9.0.10"))
        self.assertEqual(self.repo.version_file("v9.0-staging"), _version_file("9.0.10"))
        self.assertIn(
            "repos/10gen/mongo/contents/.bazelrc.target_mongo_version?ref=v9.0-staging",
            self._argv(),
        )
        self.assertIn("Accept: application/vnd.github.raw+json", self._argv())

    def test_version_file_not_found_is_none(self) -> None:
        self.run.side_effect = subprocess.CalledProcessError(
            1, [], stderr="gh: Not Found (HTTP 404)\n"
        )
        self.assertIsNone(self.repo.version_file("dsc-release-1"))

    def test_version_file_other_errors_propagate(self) -> None:
        self.run.side_effect = subprocess.CalledProcessError(
            1, [], stderr="gh: Server Error (HTTP 502)\n"
        )
        with self.assertRaises(subprocess.CalledProcessError):
            self.repo.version_file("dsc-release-9")

    def test_branch_contains_compares_the_tag_to_the_branch(self) -> None:
        for status, contains in (
            ("ahead", True),
            ("identical", True),
            ("behind", False),
            ("diverged", False),
        ):
            with self.subTest(status=status):
                self.run.return_value = _completed(f"{status}\n")
                self.assertEqual(
                    self.repo.branch_contains("dsc-release-9", "r9.1.0-rc1025"), contains
                )
                self.assertIn(
                    "repos/10gen/mongo/compare/r9.1.0-rc1025...dsc-release-9?per_page=1",
                    self._argv(),
                )


if __name__ == "__main__":
    unittest.main()
