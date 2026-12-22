"""Merge-queue quota gate (SERVER-138460).

Blocks a merge when the team owning its ticket is over its Block-on-Red hot
quota or its SECBUG quota, unless the change is exempt, fixes a failure, or carries a break-glass
override approval from the approve bot.

`decide()` is pure and table-driven; all I/O lives in `gather()`. That split is
what makes the decision exhaustively testable without mocking Jira.

Usage (local, needs a Jira PAT):
    JIRA_AUTH_PAT=<token> python -m buildscripts.monitor_build_status.merge_queue_quota_check --commit-message "SERVER-12345 ..."
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass, replace
from enum import Enum

import requests
import structlog
import yaml

from buildscripts.client.jiraclient import JiraAuth, JiraClient
from buildscripts.monitor_build_status.code_lockdown_config import CodeLockdownConfig, ScopesConfig
from buildscripts.monitor_build_status.issue_report import (
    COUNTED_STATUSES,
    IssueCategory,
    IssueReport,
)
from buildscripts.monitor_build_status.jira_service import (
    UNASSIGNED_LABEL,
    IssueTuple,
    JiraService,
)
from buildscripts.util.cmdutils import enable_logging

LOGGER = structlog.get_logger(__name__)

TICKET = re.compile(r"\b([A-Z][A-Z0-9]{1,9}-\d+)\b")
# Merge-queue subjects end with the pull request, e.g. "... (#66955)".
PULL_REQUEST = re.compile(r"\(#(\d+)\)")
EXEMPT_PROJECTS = frozenset({"BF", "AF", "SECBUG", "CVE"})
# Only the link types that mean "this fixes that". Related is a bookmark, and
# Problem/Incident marks the change that caused the failure.
FIX_LINKS = frozenset({("Fix", "outwardIssue"), ("Depends", "inwardIssue")})

# The comment-approval workflow (.github/workflows/comment-approval.yml) has this
# bot approve the pull request on a break-glass team member's behalf. The bot also
# approves for other reasons (CODEOWNERS, backport auto-merge), so a review only
# counts when its body is the override's.
BREAK_GLASS_BOT = "svc-auto-approve-bot"
BREAK_GLASS_REVIEW_BODY = re.compile(r"^Approving override from @(\S+)")
GITHUB_API = "https://api.github.com"

CODE_LOCKDOWN_CONFIG = "etc/code_lockdown.yml"
EXCEPTIONS_CONFIG = "etc/block_on_red_exceptions.yml"
JIRA_SERVER = "https://jira.mongodb.org"
MASTER_PROJECT = "mongodb-mongo-master"
PR_REQUESTER = "github_pr"
GITHUB_ORG = "10gen"
GITHUB_REPO = "mongo"


class Verdict(Enum):
    BLOCK = "block"
    PASS = "pass"
    UNRESOLVED = "unresolved"  # fail open, but always logged


@dataclass(frozen=True)
class Facts:
    """Everything the decision needs. None means 'could not resolve'."""

    ticket: str | None = None
    team: str | None = None
    assignee: str | None = None
    over_quota: bool | None = None
    exempt: bool = False
    linked_projects: frozenset[str] = frozenset()
    exempt_team: bool = False
    exempt_automation: bool = False
    links: tuple[Link, ...] = ()  # every link seen, counted or not
    hot_count: int | None = None  # informational, for the audit line
    hot_limit: int | None = None
    secbug_count: int | None = None  # None when no SECBUG quota is configured
    secbug_limit: int | None = None
    counted: tuple[str, ...] = ()  # the issues behind the counts, with their hours
    break_glass: bool = False  # the approve bot's override approval is current
    break_glass_by: str | None = None  # the break-glass member who commented


@dataclass(frozen=True)
class Finding:
    verdict: Verdict
    rule: str
    detail: str


# Evaluated in order; the first rule whose predicate holds decides.
# Adding a case means adding a row, not touching control flow.
RULES: tuple[tuple[str, object, Verdict, str], ...] = (
    # Placeholder ids like SERVER-XXX never match TICKET, so they land here too.
    ("no-ticket", lambda f: not f.ticket, Verdict.UNRESOLVED, "no ticket id in commit"),
    ("no-team", lambda f: not f.team, Verdict.UNRESOLVED, "no team assigned on the ticket"),
    ("exempt-team", lambda f: f.exempt_team, Verdict.PASS, "team is exempt from the gate"),
    (
        "exempt-automation",
        lambda f: f.exempt_automation,
        Verdict.PASS,
        "pull request author matches an exempt automation",
    ),
    ("no-quota", lambda f: f.over_quota is None, Verdict.UNRESOLVED, "quota state unavailable"),
    ("under-quota", lambda f: not f.over_quota, Verdict.PASS, "team under quota"),
    ("exempt", lambda f: f.exempt, Verdict.PASS, "VP-approved exception"),
    (
        "fix-work",
        lambda f: bool(f.linked_projects & EXEMPT_PROJECTS),
        Verdict.PASS,
        "fixes a BF/AF/security issue",
    ),
    (
        "break-glass",
        lambda f: f.break_glass,
        Verdict.PASS,
        "break-glass override approved",
    ),
)

BLOCKED = Finding(Verdict.BLOCK, "over-quota", "team over quota, no exemption")
FAILED = Finding(Verdict.UNRESOLVED, "lookup-failed", "could not evaluate the commit")


def decide(facts: Facts) -> Finding:
    for rule, holds, verdict, detail in RULES:
        if holds(facts):
            return Finding(verdict, rule, detail)
    return BLOCKED


def read_subject(revision: str | None = None) -> str:
    """The subject at `revision` (default HEAD).

    Only the subject is decided on. It is the PR title, which the commit-message
    check already requires to carry a ticket; the body is free text that cites
    unrelated tickets, so scanning it would block or pass the wrong merges. A
    merge group is a single squashed commit, so the tip subject is the whole
    group. A git failure leaves it empty: there is nothing to decide on.
    """
    command = ["git", "log", "-1", "--pretty=%s"]
    if revision:
        command.append(revision)
    try:
        return subprocess.run(command, capture_output=True, text=True, check=True).stdout.strip()
    except Exception as exc:  # noqa: BLE001 - fail open, but never silently
        LOGGER.warning("could not read the commit", error=str(exc))
        return ""


def squash_headline(
    pr_number: str | int | None,
    github_token: str | None,
    github_org: str,
    github_repo: str,
) -> str | None:
    """The headline GitHub will use when the PR squashes; None on any failure."""
    if not pr_number or not github_token:
        return None
    try:
        from buildscripts.validate_commit_message import get_non_merge_queue_squashed_commits

        commits = get_non_merge_queue_squashed_commits(
            github_org, github_repo, int(pr_number), github_token
        )
        return commits[0].message.splitlines()[0]
    except Exception as exc:  # noqa: BLE001 - fail open, but never silently
        LOGGER.warning(
            "could not fetch the squash headline; deciding on the checked-out subject",
            error=str(exc),
        )
        return None


def pull_request_from_subject(subject: str) -> int | None:
    """The PR number from the subject, or None if it has none.

    The last reference is the one GitHub appends for the queued PR. An earlier
    one is part of the PR title ("Fix regression in (#111)").
    """
    matches = PULL_REQUEST.findall(subject)
    return int(matches[-1]) if matches else None


def ticket_from_subject(subject: str) -> str | None:
    """The Jira ticket in a commit subject.

    A subject can carry more than one ticket key, for example when a PR
    title mentions another ticket. We take the first one. The others are
    just mentions, and using them would look up the wrong team and block
    or pass the wrong merge.
    """
    keys = TICKET.findall(subject)
    return keys[0] if keys else None


def approved_emails(path: str = EXCEPTIONS_CONFIG) -> frozenset[str]:
    """Emails of people with a VP-approved exception, from the checked-in list."""
    with open(path, encoding="utf-8") as handle:
        config = yaml.safe_load(handle) or {}
    entries = config.get("exceptions", []) if isinstance(config, dict) else []
    emails = set()
    for entry in entries:
        # A malformed row must not take the whole gate down.
        if isinstance(entry, dict) and entry.get("email"):
            emails.add(str(entry["email"]).lower())
        else:
            LOGGER.warning("Ignoring malformed exceptions entry", entry=entry)
    return frozenset(emails)


def exempt_teams(path: str = EXCEPTIONS_CONFIG) -> frozenset[str]:
    """Teams the gate does not charge, whatever their quota says.

    A malformed list exempts nobody rather than everybody: a bare string would
    otherwise iterate into a set of characters, and raising would fail the run
    open.
    """
    with open(path, encoding="utf-8") as handle:
        loaded = yaml.safe_load(handle) or {}
    if not isinstance(loaded, dict):
        print(f"  {path} is not a mapping; ignoring it")
        return frozenset()

    teams = loaded.get("teams") or []
    if not isinstance(teams, list) or not all(isinstance(team, str) for team in teams):
        print(f"  teams: in {path} is not a list of team names; ignoring it")
        return frozenset()
    return frozenset(teams)


@dataclass(frozen=True)
class BreakGlass:
    approved: bool
    by: str | None = None  # the break-glass member whose comment triggered it


NO_OVERRIDE = BreakGlass(approved=False)


def break_glass_from_reviews(reviews: list[dict], head_sha: str) -> BreakGlass:
    """Whether the approve bot's latest override review still approves `head_sha`.

    Reviews arrive oldest first, so the last override review is the one in force:
    a later dismissal replaces it. The review must be on the commit being merged,
    because a push after the override is code nobody approved.
    """
    latest = None
    for review in reviews:
        user = (review.get("user") or {}).get("login")
        match = BREAK_GLASS_REVIEW_BODY.match(review.get("body") or "")
        if user == BREAK_GLASS_BOT and match:
            latest = (review, match.group(1))

    if latest is None:
        return NO_OVERRIDE
    review, by = latest
    if review.get("state") != "APPROVED" or review.get("commit_id") != head_sha:
        return NO_OVERRIDE
    return BreakGlass(approved=True, by=by)


def github_get(url: str, token: str, params: dict | None = None):
    response = requests.get(
        url,
        params=params,
        headers={"Authorization": f"token {token}", "Accept": "application/vnd.github+json"},
        timeout=30,
    )
    response.raise_for_status()
    return response


def fetch_break_glass(pull_request: int) -> BreakGlass:
    """Read the pull request from GitHub and look for the bot's override approval.

    Raises on any failure, including a missing token. `evaluate` catches it and
    ignores the override.
    """
    token = os.environ.get("GITHUB_TOKEN")
    if not token:
        raise RuntimeError("GITHUB_TOKEN is not set, cannot read the pull request's reviews")
    org = os.environ.get("GITHUB_ORG", "10gen")
    repo = os.environ.get("GITHUB_REPO", "mongo")
    base = f"{GITHUB_API}/repos/{org}/{repo}/pulls/{pull_request}"

    head_sha = github_get(base, token).json()["head"]["sha"]

    reviews: list[dict] = []
    page = 1
    while True:
        batch = github_get(f"{base}/reviews", token, {"per_page": 100, "page": page}).json()
        reviews.extend(batch)
        if len(batch) < 100:
            break
        page += 1
    return break_glass_from_reviews(reviews, head_sha)


def pull_request_author(
    pull_request: int | str | None, token: str | None, org: str, repo: str
) -> str | None:
    """Login of the account that opened the pull request; None if it cannot be read.

    The app is the automation's identity, and GitHub sets it, so unlike a commit
    email it cannot be claimed by whoever writes the commit. An unreadable one
    exempts nobody rather than failing the run.
    """
    if not pull_request or not token:
        return None
    try:
        response = github_get(f"{GITHUB_API}/repos/{org}/{repo}/pulls/{pull_request}", token)
        return (response.json().get("user") or {}).get("login") or None
    except Exception as exc:  # noqa: BLE001 - an exemption that cannot be read is not one
        print(f"  could not read the pull request author ({type(exc).__name__}: {exc})")
        return None


def automation_apps(path: str = EXCEPTIONS_CONFIG) -> frozenset[str]:
    """Logins of the exempt automations, from the checked-in list.

    A malformed list exempts nobody rather than everybody, and never fails the
    run open.
    """
    with open(path, encoding="utf-8") as handle:
        loaded = yaml.safe_load(handle) or {}
    if not isinstance(loaded, dict):
        print(f"  {path} is not a mapping; ignoring it")
        return frozenset()

    entries = loaded.get("automations") or []
    if not isinstance(entries, list):
        print(f"  automations: in {path} is not a list of apps; ignoring it")
        return frozenset()
    apps = set()
    for entry in entries:
        if isinstance(entry, dict) and isinstance(entry.get("app"), str):
            apps.add(entry["app"].lower())
        else:
            print(f"  automations: in {path} has an entry without an app; ignoring it")
    return frozenset(apps)


def assignee_email(issue) -> str | None:
    """The ticket's assignee, as a corporate address.

    Jira always holds an @mongodb.com identity here, unlike the git commit
    author — which is frequently a GitHub noreply or personal address.
    """
    assignee = getattr(issue.fields, "assignee", None)
    return (getattr(assignee, "emailAddress", None) or None) if assignee else None


@dataclass(frozen=True)
class Link:
    """One link on the ticket, and whether it counts as fix work."""

    key: str
    link_type: str
    counted: bool


def links_seen(issue) -> tuple[Link, ...]:
    """Every link on the ticket, so the log can say why one did not count."""
    seen = []
    for link in getattr(issue.fields, "issuelinks", None) or []:
        link_type = getattr(link, "type", None)
        if link_type is None:
            continue
        for side in ("inwardIssue", "outwardIssue"):
            other = getattr(link, side, None)
            if other is not None:
                seen.append(
                    Link(
                        key=other.key,
                        link_type=link_type.name,
                        counted=(link_type.name, side) in FIX_LINKS,
                    )
                )
    return tuple(seen)


def linked_projects(issue) -> frozenset[str]:
    """Project keys of the issues this one fixes, by link type."""
    return frozenset(link.key.split("-")[0] for link in links_seen(issue) if link.counted)


def team_issues(
    team: str,
    jira_service: JiraService,
    scopes: list[ScopesConfig],
    category: IssueCategory,
    grace_period_days: int,
) -> list[IssueTuple]:
    """`team`'s `category` issues past the grace period across every scope, as the daily post counts."""
    report = IssueReport.empty()
    for scope in scopes:
        query = getattr(scope.jira_queries, category.value)
        if query:
            for issue in jira_service.fetch_issues(
                query, COUNTED_STATUSES.get(category, frozenset())
            ):
                report.add_issue(category, issue)
    return report.get_issues(category, grace_period_days * 24, [team])


def gather(
    ticket: str,
    jira_client: JiraClient,
    config: CodeLockdownConfig,
    exceptions: frozenset[str],
    teams_exempt: frozenset[str] = frozenset(),
    automation_apps: frozenset[str] = frozenset(),
    pr_author: str | None = None,
) -> Facts | None:
    """Resolve one ticket into the facts `decide()` needs. Read-only.

    Returns None when the key is not a Jira issue at all — a word-number token
    like UTF-8 matches the ticket pattern but is not a ticket.
    """
    issues = list(jira_client.get_issues(f"key = {ticket}"))
    if not issues:
        return None

    issue = issues[0]
    assignee = assignee_email(issue)
    exempt = bool(assignee) and assignee.lower() in exceptions
    team = IssueTuple.from_jira_issue(issue).assigned_team
    if team == UNASSIGNED_LABEL:
        # "~ Unassigned" is a truthy string; no-team must be able to fire.
        team = None
    links = links_seen(issue)
    fix_projects = frozenset(link.key.split("-")[0] for link in links if link.counted)
    automation_exempt = pr_author is not None and pr_author.lower() in automation_apps
    if automation_exempt:
        # Skip the quota lookup - the app alone decides, whatever the quota says.
        return Facts(
            ticket=ticket,
            team=team,
            assignee=assignee,
            exempt=exempt,
            linked_projects=fix_projects,
            exempt_automation=True,
            links=links,
        )
    if team in teams_exempt:
        # Skip the quota lookup — nothing is counted for an exempt team — but
        # keep the rest, or the log reports findings it never looked for.
        return Facts(
            ticket=ticket,
            team=team,
            assignee=assignee,
            exempt=exempt,
            linked_projects=fix_projects,
            links=links,
            exempt_team=True,
        )
    if team is None:
        return Facts(
            ticket=ticket,
            assignee=assignee,
            exempt=exempt,
            linked_projects=fix_projects,
            links=links,
        )

    jira_service = JiraService(jira_client)
    notification = config.notifications[0]
    scopes = notification.scopes
    thresholds = config.get_team_thresholds(team, notification.thresholds.team)

    counted = team_issues(
        team, jira_service, scopes, IssueCategory.HOT, thresholds.hot.grace_period_days
    )
    count = len(counted)
    limit = thresholds.hot.count
    secbug_count = secbug_limit = None
    if thresholds.secbug and any(scope.jira_queries.secbug for scope in scopes):
        secbugs = team_issues(
            team, jira_service, scopes, IssueCategory.SECBUG, thresholds.secbug.grace_period_days
        )
        secbug_count = len(secbugs)
        secbug_limit = thresholds.secbug.count
        counted += secbugs
    secbug_over = secbug_count is not None and secbug_count > secbug_limit
    return Facts(
        ticket=ticket,
        team=team,
        assignee=assignee,
        over_quota=count > limit or secbug_over,
        exempt=exempt,
        linked_projects=fix_projects,
        links=links,
        hot_count=count,
        hot_limit=limit,
        secbug_count=secbug_count,
        secbug_limit=secbug_limit,
        counted=tuple(f"{i.key} ({i.team_assignment_duration_hours}h)" for i in counted),
    )


def evaluate(
    commit_message: str,
    jira_client: JiraClient,
    config: CodeLockdownConfig,
    exceptions: frozenset[str],
    teams_exempt: frozenset[str] = frozenset(),
    break_glass_lookup: Callable[[int], BreakGlass] | None = None,
    automation_apps: frozenset[str] = frozenset(),
    pr_author: str | None = None,
) -> tuple[Finding, Facts | None]:
    """Decide on the ticket the subject names.

    The break-glass lookup is a GitHub round trip, so it only happens when
    everything else has already decided to block. If it fails, the override is
    ignored and the block stands.
    """
    ticket = ticket_from_subject(commit_message)
    if ticket is None:
        return Finding(Verdict.UNRESOLVED, "no-ticket", "no ticket id in commit"), None

    facts = gather(
        ticket, jira_client, config, exceptions, teams_exempt, automation_apps, pr_author
    )
    if facts is None:
        return Finding(Verdict.UNRESOLVED, "not-an-issue", "not a Jira issue"), None

    finding = decide(facts)
    pull_request = pull_request_from_subject(commit_message)
    if finding is BLOCKED and break_glass_lookup and pull_request is not None:
        try:
            override = break_glass_lookup(pull_request)
        except Exception as exc:  # noqa: BLE001 - the override is optional, so ignore it
            print(f"  break-glass lookup failed, ignoring it ({type(exc).__name__}: {exc})")
            override = NO_OVERRIDE
        facts = replace(facts, break_glass=override.approved, break_glass_by=override.by)
        finding = decide(facts)
    return finding, facts


def enforce_requested() -> bool:
    """Whether to block merges.

    On unless the project variable says otherwise. Infrastructure failures fail
    open — a Jira outage must not stop merges — but the policy is the other way:
    an unset variable must not quietly turn the gate back into a dry run.
    """
    return os.environ.get("MERGE_QUEUE_QUOTA_ENFORCE", "true").strip().lower() != "false"


def print_audit(finding: Finding, facts: Facts | None) -> None:
    """The whole decision, so a block can be read without a Jira round trip."""
    print(f"=== merge queue quota check: {finding.verdict.value} ===")
    print(f"{finding.verdict.value}: {finding.detail}  [{finding.rule}]")
    if facts is None:
        return
    print(f"  ticket    {facts.ticket or '-'}")
    # An exempt team is never counted, so there is no quota to show.
    quota = f"  hot={facts.hot_count}/{facts.hot_limit}" if facts.hot_count is not None else ""
    if facts.secbug_count is not None:
        quota += f"  secbug={facts.secbug_count}/{facts.secbug_limit}"
    print(f"  team      {facts.team or '-'}{quota}")
    if facts.counted:
        print(f"  counted   {', '.join(facts.counted)}")
    print(
        f"  assignee  {facts.assignee or '(unassigned)'}  exempt={facts.exempt}"
        f"  automation={facts.exempt_automation}"
    )
    if facts.break_glass:
        print(f"  override  break-glass approved on behalf of {facts.break_glass_by}")
    print_links(facts.links)
    if finding.verdict is Verdict.BLOCK:
        counts = f"the hot count to {facts.hot_limit} or below"
        if facts.secbug_count is not None:
            counts += f" and the SECBUG count to {facts.secbug_limit} or below"
        print(
            f'  to merge: on the BF, AF or SECBUG, link "depends on" to {facts.ticket},'
            f" or get {counts},"
            " or have a mongo-break-glass member comment the override on the PR"
        )


NOT_COUNTED = "not counted (only Fix and Depends count)"


def print_links(links: tuple[Link, ...]) -> None:
    """Name the type, so a rejected link is not mistaken for a missing one.

    Only the projects the rule can use: a link to another SERVER ticket cannot
    change the verdict, and listing it only buries the one that could.
    """
    relevant = [link for link in links if link.key.split("-")[0] in EXEMPT_PROJECTS]
    if not relevant:
        print("  links     none to a BF, AF or security issue")
        return

    # One line per linked issue: a pair can carry more than one link.
    by_key: dict[str, list[Link]] = {}
    for link in relevant:
        by_key.setdefault(link.key, []).append(link)
    for index, (key, group) in enumerate(by_key.items()):
        lead = "  links   " if index == 0 else "          "
        kinds = ", ".join(dict.fromkeys(link.link_type for link in group))
        note = "counted" if any(link.counted for link in group) else NOT_COUNTED
        print(f"{lead} {key}  {kinds}  {note}")


def write_verdict(
    path: str | None, commit_message: str, finding: Finding, facts: Facts | None
) -> None:
    """Temporary dry-run record. Nothing is written unless a path is given."""
    if not path:
        return
    try:
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(
                {
                    "pr": pull_request_from_subject(commit_message),
                    "team": facts.team if facts else None,
                    "verdict": finding.verdict.value,
                    "rule": finding.rule,
                },
                handle,
            )
    except OSError as exc:
        print(f"  could not write the verdict record: {exc}")


def main(
    commit_message: str | None = None,
    revision: str | None = None,
    dry_run: bool = True,
    verdict_file: str | None = None,
    project: str | None = None,
    requester: str | None = None,
    pr_number: str | None = None,
    github_token: str | None = None,
    github_org: str | None = None,
    github_repo: str | None = None,
) -> int:
    enable_logging(verbose=False)
    # The gate was announced for the master branch only. Only PR runs can be
    # steered away from it: a project that gains a merge queue later should be
    # protected too, and any other requester is not a merge a human asked for.
    # A release-branch run must pass, never fail.
    project = project or os.environ.get("PROJECT")
    requester = requester or os.environ.get("REQUESTER")
    pr_number = pr_number or os.environ.get("PR_NUMBER")
    github_token = github_token or os.environ.get("GITHUB_TOKEN")
    github_org = github_org or os.environ.get("GITHUB_ORG", GITHUB_ORG)
    github_repo = github_repo or os.environ.get("GITHUB_REPO", GITHUB_REPO)
    if requester == PR_REQUESTER and project and project != MASTER_PROJECT:
        print(f"  skipping: the gate runs on {MASTER_PROJECT} only, not {project}")
        return 0
    # On a PR run the checkout is the PR's last commit; decide on the headline
    # the merge queue will squash to. A failed fetch falls back to the
    # checked-out subject.
    if requester == PR_REQUESTER:
        headline = squash_headline(pr_number, github_token, github_org, github_repo)
        if headline:
            commit_message = headline
    # The app that opened the pull request is the automation's identity. Only a
    # pull request run has one, and the merge-queue path has no single author to
    # read, so a merge queue re-enabled here would need its own way to exempt them.
    pr_author = (
        pull_request_author(pr_number, github_token, github_org, github_repo)
        if requester == PR_REQUESTER
        else None
    )
    # The subject to decide on when none was passed in by hand.
    subject = read_subject(revision)
    commit_message = commit_message.splitlines()[0] if commit_message else subject

    try:
        config = CodeLockdownConfig.from_yaml_config(CODE_LOCKDOWN_CONFIG)
        finding, facts = evaluate(
            commit_message,
            JiraClient(JIRA_SERVER, JiraAuth()),
            config,
            approved_emails(),
            exempt_teams(),
            fetch_break_glass,
            automation_apps=automation_apps(),
            pr_author=pr_author,
        )
    except Exception as exc:  # noqa: BLE001 - fail open, but never silently
        print(f"unresolved: could not evaluate the commit ({type(exc).__name__}: {exc})")
        print("  failing open: a lookup failure must not block a merge")
        finding, facts = FAILED, None

    try:
        print_audit(finding, facts)
    except Exception as exc:  # noqa: BLE001 - diagnostics must never fail the gate
        print(f"  could not print the audit line: {type(exc).__name__}: {exc}")

    # Written on every path, including the fail-open one: the upload step
    # expects the file, and a missing one would fail the task.
    write_verdict(verdict_file, commit_message, finding, facts)

    if dry_run:
        print("  dry-run: reporting only, not blocking")
        return 0
    return 1 if finding.verdict is Verdict.BLOCK else 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--revision", help="revision to read the commit message from (default HEAD)"
    )
    parser.add_argument("--commit-message", help="commit message (default: read from git)")
    parser.add_argument("--enforce", action="store_true", help="exit non-zero to block the merge")
    parser.add_argument(
        "--verdict-file",
        help="write a one-line verdict record here (temporary, for the dry run)",
    )
    args = parser.parse_args()
    sys.exit(
        main(
            args.commit_message,
            args.revision,
            dry_run=not (args.enforce or enforce_requested()),
            verdict_file=args.verdict_file,
        )
    )
