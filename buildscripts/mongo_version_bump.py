"""Plan MONGO_VERSION bumps for .github/workflows/_update-mongo-version-impl.yml.

Maps the triggering event (a release tag, or a newly created hotfix or DSC
release branch) to the branches whose MONGO_VERSION should be bumped and the
version each should target. Prints the targets as a JSON list on stdout.

Standard library only: the workflow checks out just this file.
"""

import argparse
import json
import re
import subprocess
import sys
import urllib.parse
from collections.abc import Sequence
from dataclasses import dataclass, field
from enum import StrEnum
from typing import Protocol

MONGO_VERSION_FILE = ".bazelrc.target_mongo_version"

# DSC (disaggregated storage) releases are rc tags with a continuing counter
# starting at 1000, e.g. r9.0.0-rc1020 -> r9.1.0-rc1021.
DSC_RC_MIN = 1000

# ASCII only: \d otherwise matches non-ASCII digits, which int() accepts.
_MONGO_VERSION_LINE = re.compile(
    r"^common --define=MONGO_VERSION=(\S+)[ \t\r]*$", re.MULTILINE | re.ASCII
)
_RELEASE_PREFIX = re.compile(r"(\d+)\.(\d+)\.(\d+)", re.ASCII)
_RELEASE = re.compile(r"\d+\.\d+\.\d+", re.ASCII)
_RC_SUFFIX = re.compile(r"-rc(\d+)\Z", re.ASCII)
_GA_TAG = re.compile(r"r(\d+)\.(\d+)\.(\d+)", re.ASCII)
_RC_TAG = re.compile(r"r(\d+\.\d+\.\d+)-rc(\d+)", re.ASCII)
_HOTFIX_BRANCH = re.compile(r"v(\d+\.\d+\.\d+)-hotfix", re.ASCII)
_DSC_BRANCH = re.compile(r"dsc-release-(\d+)", re.ASCII)


class RefusedError(Exception):
    """The bump cannot be planned safely; the workflow must fail."""


class Kind(StrEnum):
    GA = "ga"
    HOTFIX = "hotfix"
    DSC = "dsc"


class RepoState(Protocol):
    def version_file(self, branch: str) -> str | None:
        """Contents of MONGO_VERSION_FILE on ``branch``, or None if it or the branch is absent."""

    def dsc_branches(self) -> list[str]:
        """Names of branches starting with ``dsc-release-``."""

    def tags(self) -> list[str]:
        """Names of tags starting with ``r``."""

    def branch_contains(self, branch: str, tag: str) -> bool:
        """Whether ``tag`` is reachable from ``branch``."""


@dataclass(frozen=True)
class Event:
    name: str
    ref_type: str
    ref_name: str
    created: bool = False
    dispatch_branch: str = ""


@dataclass(frozen=True)
class Target:
    kind: Kind
    branch: str
    current_version: str
    new_version: str
    trigger: str

    @property
    def _staging(self) -> bool:
        return self.branch.endswith("-staging")

    @property
    def jira_branch(self) -> str:
        """The release branch named in Jira: changes land on staging but ship from the bare branch."""
        return self.branch.removesuffix("-staging")

    @property
    def request_backport(self) -> bool:
        return self.kind is Kind.GA

    @property
    def backport_ticket_expected(self) -> bool:
        return self.kind is Kind.GA and self._staging

    @property
    def auto_merge_expected(self) -> bool:
        return self.kind is not Kind.GA or self._staging

    @property
    def jira_summary(self) -> str:
        # GA keeps its original summary so reprocessed tags find their existing tickets.
        if self.kind is Kind.GA:
            return f"Bump MONGO_VERSION to {self.new_version}"
        return f"Bump MONGO_VERSION to {self.new_version} on {self.branch}"

    @property
    def pr_branch(self) -> str:
        # Names the branch: hotfix and DSC bumps can share a version with another branch.
        if self.kind is Kind.GA:
            return f"auto/update-mongo-version-{self.new_version}"
        return f"auto/update-mongo-version-{self.branch}-{self.new_version}"

    def to_json(self) -> dict[str, str]:
        def flag(value: bool) -> str:
            return "true" if value else "false"

        return {
            "branch": self.branch,
            "jira_branch": self.jira_branch,
            "current_version": self.current_version,
            "new_version": self.new_version,
            "trigger": self.trigger,
            "jira_summary": self.jira_summary,
            "pr_branch": self.pr_branch,
            "request_backport": flag(self.request_backport),
            "backport_ticket_expected": flag(self.backport_ticket_expected),
            "auto_merge_expected": flag(self.auto_merge_expected),
        }


@dataclass
class Plan:
    targets: list[Target] = field(default_factory=list)
    notices: list[str] = field(default_factory=list)


def parse_mongo_version_file(text: str) -> str:
    match = _MONGO_VERSION_LINE.search(text)
    if not match:
        raise RefusedError(f"{MONGO_VERSION_FILE} has no MONGO_VERSION line to update")
    return match.group(1)


def _release(version: str) -> tuple[int, int, int]:
    match = _RELEASE_PREFIX.match(version)
    if not match:
        raise RefusedError(f"could not parse MAJOR.MINOR.PATCH from '{version}'")
    major, minor, patch = (int(part) for part in match.groups())
    return major, minor, patch


def _dsc_rc(version: str) -> int:
    """The DSC rc number of ``version``, or -1 when it carries none."""
    match = _RC_SUFFIX.search(version)
    rc = int(match.group(1)) if match else -1
    return rc if rc >= DSC_RC_MIN else -1


def _order_key(kind: Kind, version: str) -> tuple[int, ...]:
    # GA: release numbers only, so a current 8.0.28-rc0 counts as 8.0.28.
    # Hotfix: a suffixed value sorts just below its release.
    # DSC: the rc counter too; a value with no DSC rc sorts lowest.
    match kind:
        case Kind.GA:
            return _release(version)
        case Kind.HOTFIX:
            return (*_release(version), 0 if _RELEASE.fullmatch(version) else -1)
        case Kind.DSC:
            return (*_release(version), _dsc_rc(version))


def _current_version(repo: RepoState, branch: str) -> str:
    text = repo.version_file(branch)
    if text is None:
        raise RefusedError(f"{MONGO_VERSION_FILE} or the branch does not exist: {branch}")
    return parse_mongo_version_file(text)


def _accept_bump(plan: Plan, target: Target, *, skip_if_past: bool = False) -> None:
    current = _order_key(target.kind, target.current_version)
    new = _order_key(target.kind, target.new_version)
    if new == current:
        plan.notices.append(f"{target.branch} already targets {target.current_version}")
    elif new < current and skip_if_past:
        # A scanned train already past this release has moved on; not an error.
        plan.notices.append(f"{target.branch} is already past {target.new_version}")
    elif new < current:
        raise RefusedError(
            f"refusing to move MONGO_VERSION on {target.branch} backwards:"
            f" {target.current_version} -> {target.new_version}"
        )
    else:
        plan.targets.append(target)


def _scanned_version(repo: RepoState, branch: str) -> str | None:
    """MONGO_VERSION of a branch found by scanning, or None when it has no usable one."""
    text = repo.version_file(branch)
    if text is None:
        return None
    try:
        version = parse_mongo_version_file(text)
        _release(version)
    except RefusedError:
        return None
    return version


def _sorted_dsc_branches(repo: RepoState) -> list[str]:
    numbered = [
        (int(m.group(1)), b) for b in repo.dsc_branches() if (m := _DSC_BRANCH.fullmatch(b))
    ]
    return [branch for _, branch in sorted(numbered)]


def _next_dsc_rc(tags: Sequence[str], *, released: int | None = None) -> int:
    rcs = [int(m.group(2)) for tag in tags if (m := _RC_TAG.fullmatch(tag))]
    dsc_rcs = [rc for rc in rcs if rc >= DSC_RC_MIN]
    if released is not None:
        # The tag being planned counts even if the listing does not include it yet.
        dsc_rcs.append(released)
    if not dsc_rcs:
        raise RefusedError("found no DSC release tags to continue the rc counter from")
    return max(dsc_rcs) + 1


def _plan_tag(tag: str, repo: RepoState) -> Plan:
    plan = Plan()
    trigger = f"tag `{tag}`"

    if ga := _GA_TAG.fullmatch(tag):
        major, minor, patch = (int(part) for part in ga.groups())
        # Major 7+ branches promote through a staging branch; older majors commit directly.
        branch = f"v{major}.{minor}-staging" if major >= 7 else f"v{major}.{minor}"
        new_version = f"{major}.{minor}.{patch + 1}"
        current = _current_version(repo, branch)
        _accept_bump(plan, Target(Kind.GA, branch, current, new_version, trigger))
        return plan

    rc = _RC_TAG.fullmatch(tag)
    if not rc or int(rc.group(2)) < DSC_RC_MIN:
        plan.notices.append(f"skipping tag {tag}: pre-release tag - not a GA or DSC release")
        return plan

    released = tag.removeprefix("r")
    next_rc = _next_dsc_rc(repo.tags(), released=int(rc.group(2)))
    new_version = f"{rc.group(1)}-rc{next_rc}"
    matched = False
    for branch in _sorted_dsc_branches(repo):
        current = _scanned_version(repo, branch)
        if current is None:
            plan.notices.append(
                f"skipping {branch}: no usable MONGO_VERSION in {MONGO_VERSION_FILE}"
            )
            continue
        # Containment alone is not enough: trains cut from master contain older
        # trains' tags. A train targeting the released version moves on even
        # without the tag.
        same_release = _release(current) == _release(released)
        if current == released or (same_release and repo.branch_contains(branch, tag)):
            matched = True
            target = Target(Kind.DSC, branch, current, new_version, trigger)
            _accept_bump(plan, target, skip_if_past=True)
    if not matched:
        plan.notices.append(f"no dsc-release branch contains {tag} or targets {released}")
    return plan


def _plan_branch(branch: str, trigger: str, repo: RepoState, *, dispatched: bool) -> Plan:
    plan = Plan()
    if hotfix := _HOTFIX_BRANCH.fullmatch(branch):
        current = _current_version(repo, branch)
        _accept_bump(plan, Target(Kind.HOTFIX, branch, current, hotfix.group(1), trigger))
    elif _DSC_BRANCH.fullmatch(branch):
        current = _current_version(repo, branch)
        major, minor, patch = _release(current)
        new_version = f"{major}.{minor}.{patch}-rc{_next_dsc_rc(repo.tags())}"
        _accept_bump(plan, Target(Kind.DSC, branch, current, new_version, trigger))
    elif dispatched:
        raise RefusedError(f"{branch} is not a hotfix or DSC release branch")
    else:
        plan.notices.append(f"skipping branch {branch}: not a hotfix or DSC release branch")
    return plan


def plan_bumps(event: Event, repo: RepoState) -> Plan:
    if event.name == "workflow_dispatch":
        if not event.dispatch_branch:
            raise RefusedError("workflow_dispatch requires a branch input")
        branch = event.dispatch_branch
        return _plan_branch(branch, f"manual dispatch for `{branch}`", repo, dispatched=True)
    if event.ref_type == "tag":
        return _plan_tag(event.ref_name, repo)
    if not event.created:
        return Plan(notices=[f"skipping push to {event.ref_name}: only branch creation bumps it"])
    trigger = f"creation of branch `{event.ref_name}`"
    return _plan_branch(event.ref_name, trigger, repo, dispatched=False)


class GitHubRepo:
    """RepoState backed by the GitHub REST API via the ``gh`` CLI."""

    def __init__(self, repo: str) -> None:
        self._repo = repo

    def _api(self, *args: str) -> str:
        return subprocess.run(
            ["gh", "api", *args], check=True, capture_output=True, text=True
        ).stdout

    def _matching_refs(self, prefix: str) -> list[str]:
        out = self._api(
            "--paginate", f"repos/{self._repo}/git/matching-refs/{prefix}", "--jq", ".[].ref"
        )
        namespace = prefix.split("/", 1)[0]
        return [ref.removeprefix(f"refs/{namespace}/") for ref in out.splitlines() if ref]

    def version_file(self, branch: str) -> str | None:
        path = f"repos/{self._repo}/contents/{MONGO_VERSION_FILE}?ref={urllib.parse.quote(branch)}"
        try:
            return self._api("-H", "Accept: application/vnd.github.raw+json", path)
        except subprocess.CalledProcessError as exc:
            if "HTTP 404" in exc.stderr:
                return None
            raise

    def dsc_branches(self) -> list[str]:
        return self._matching_refs("heads/dsc-release-")

    def tags(self) -> list[str]:
        return self._matching_refs("tags/r")

    def branch_contains(self, branch: str, tag: str) -> bool:
        base, head = urllib.parse.quote(tag), urllib.parse.quote(branch)
        status = self._api(
            f"repos/{self._repo}/compare/{base}...{head}?per_page=1", "--jq", ".status"
        )
        return status.strip() in ("ahead", "identical")


def _workflow_command(command: str, message: str) -> str:
    # Escaped as in @actions/core so input text cannot start a command of its own.
    escaped = message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    return f"::{command}::{escaped}"


def _parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", required=True, help="OWNER/NAME of the repository to query")
    parser.add_argument("--event-name", required=True)
    parser.add_argument("--ref-type", required=True)
    parser.add_argument("--ref-name", required=True)
    parser.add_argument("--created", default="false")
    parser.add_argument("--dispatch-branch", default="")
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None, repo: RepoState | None = None) -> int:
    args = _parse_args(argv)
    event = Event(
        name=args.event_name,
        ref_type=args.ref_type,
        ref_name=args.ref_name,
        created=args.created == "true",
        dispatch_branch=args.dispatch_branch,
    )
    try:
        plan = plan_bumps(event, repo or GitHubRepo(args.repo))
    except RefusedError as exc:
        print(_workflow_command("error", str(exc)), file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as exc:
        print(
            _workflow_command("error", f"GitHub API call failed: {exc.stderr.strip()}"),
            file=sys.stderr,
        )
        return 1
    for notice in plan.notices:
        print(_workflow_command("notice", notice), file=sys.stderr)
    print(json.dumps([target.to_json() for target in plan.targets]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
