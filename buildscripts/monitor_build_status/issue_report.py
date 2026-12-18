from __future__ import annotations

from enum import Enum
from typing import Iterable, NamedTuple, Optional

from buildscripts.monitor_build_status.jira_service import IssueTuple


class IssueCategory(str, Enum):
    HOT = "hot"
    COLD = "cold"
    SECBUG = "secbug"


# A SECBUG's grace period counts only time waiting for triage, added up over every visit.
COUNTED_STATUSES = {IssueCategory.SECBUG: frozenset({"Needs Triage", "App Team Review"})}


class CategorizedIssues(NamedTuple):
    hot: set[IssueTuple]
    cold: set[IssueTuple]
    secbug: set[IssueTuple]

    @classmethod
    def empty(cls) -> CategorizedIssues:
        return cls(hot=set(), cold=set(), secbug=set())

    def add_issues(
        self,
        hot: Iterable[IssueTuple],
        cold: Iterable[IssueTuple],
        secbug: Iterable[IssueTuple] = (),
    ) -> None:
        self.hot.update(hot)
        self.cold.update(cold)
        self.secbug.update(secbug)

    def add_issue(self, category: IssueCategory, issue: IssueTuple) -> None:
        """
        Add Issue data to report.

        :param category: Issue category.
        :param issue: IssueTuple representing issue.
        """
        if not isinstance(category, IssueCategory):
            raise ValueError(f"Invalid category: {category}")
        getattr(self, category.value).add(issue)

    def add(self, more_issues: CategorizedIssues) -> None:
        """
        Add categorized BFs to report.

        :param more_issues: CategorizedIssues to add.
        """
        self.hot.update(more_issues.hot)
        self.cold.update(more_issues.cold)
        self.secbug.update(more_issues.secbug)


class IssueReport(NamedTuple):
    team_reports: dict[str, CategorizedIssues]

    @classmethod
    def empty(cls) -> IssueReport:
        return cls(team_reports={})

    def add_issues(
        self,
        hot: Iterable[IssueTuple],
        cold: Iterable[IssueTuple],
        secbug: Iterable[IssueTuple] = (),
    ) -> None:
        for item in hot:
            self.add_issue(IssueCategory.HOT, item)
        for item in cold:
            self.add_issue(IssueCategory.COLD, item)
        for item in secbug:
            self.add_issue(IssueCategory.SECBUG, item)

    def add_issue(self, category: IssueCategory, item: IssueTuple) -> None:
        """
        Add Issue data to report.

        :param category: Issue category.
        :param item: IssueTuple representing issue.
        """
        if item.assigned_team not in self.team_reports:
            self.team_reports[item.assigned_team] = CategorizedIssues.empty()
        self.team_reports[item.assigned_team].add_issue(category, item)

    def get_issues(
        self,
        category: IssueCategory,
        min_team_assignment_duration_hours: Optional[int] = None,
        assigned_teams: Optional[list[str]] = None,
    ) -> list[IssueTuple]:
        """
        Issues for a given criteria.

        :param category: Issue category.
        :param min_team_assignment_duration_hours: Only issues where the team assignment
            duration (customfield_28250) is at least this many hours. Issues below this
            threshold are still within the grace period and are excluded.
        :param assigned_teams: List of Assigned teams criterion, all teams if None.
        :return: Matching issues.
        """
        if min_team_assignment_duration_hours is None:
            min_team_assignment_duration_hours = 0

        team_reports = self.team_reports.values()
        if assigned_teams is not None:
            team_reports = [
                self.team_reports.get(team, CategorizedIssues.empty()) for team in assigned_teams
            ]

        matching = []
        for team_report in team_reports:
            issues = getattr(team_report, category.value)
            matching.extend(
                item
                for item in issues
                if item.team_assignment_duration_hours >= min_team_assignment_duration_hours
            )
        return matching

    def get_issue_count(
        self,
        category: IssueCategory,
        min_team_assignment_duration_hours: Optional[int] = None,
        assigned_teams: Optional[list[str]] = None,
    ) -> int:
        """Count of the issues `get_issues` returns for the same criteria."""
        return len(self.get_issues(category, min_team_assignment_duration_hours, assigned_teams))
