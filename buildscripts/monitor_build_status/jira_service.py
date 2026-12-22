from __future__ import annotations

from datetime import datetime, timedelta, timezone
from enum import Enum
from typing import Any, NamedTuple, Optional

import dateutil.parser
from jira import Issue

from buildscripts.client.jiraclient import JiraClient

UNASSIGNED_LABEL = "~ Unassigned"

# The clock stops from the earliest Saturday in Sydney (summer time) to the latest Monday in
# California (winter time), so the weekend is covered whatever daylight saving does.
WEEKEND_START = timedelta(days=4, hours=13)
WEEKEND_END = timedelta(days=7, hours=8)


def weekday_time(start: datetime, end: datetime) -> timedelta:
    """Time from start to end, leaving out every weekend."""
    start = start.astimezone(timezone.utc)
    end = end.astimezone(timezone.utc)
    if end <= start:
        return timedelta(0)
    elapsed = end - start
    week = start.replace(hour=0, minute=0, second=0, microsecond=0) - timedelta(
        days=start.weekday() + 7
    )
    while week < end:
        overlap = min(end, week + WEEKEND_END) - max(start, week + WEEKEND_START)
        if overlap > timedelta(0):
            elapsed -= overlap
        week += timedelta(days=7)
    return elapsed


def weekday_hours(start: datetime, end: datetime) -> int:
    """Whole hours from start to end, leaving out every weekend."""
    return int(weekday_time(start, end).total_seconds() / 3600)


def _teams(value: Optional[str]) -> frozenset[str]:
    return frozenset(team.strip() for team in (value or "").split(",") if team.strip())


def time_in_statuses(issue: Issue, statuses: frozenset[str], team: str, now: datetime) -> timedelta:
    """Weekday time the issue has spent in `statuses` with `team`, over every visit.

    Built from the status and team history: each change ends one stretch and starts the next.
    Before the first change of each field, the issue had that change's old value, since creation.
    """
    changes = sorted(
        (
            (dateutil.parser.parse(history.created), item.field, item.fromString, item.toString)
            for history in getattr(getattr(issue, "changelog", None), "histories", None) or []
            for item in history.items
            if item.field in ("status", "Assigned Teams")
        ),
        key=lambda change: change[0],
    )
    first = {}
    for _, field, from_value, _ in changes:
        first.setdefault(field, from_value)
    status = first.get("status", issue.fields.status.name)
    teams = _teams(first["Assigned Teams"]) if "Assigned Teams" in first else frozenset({team})
    stretch_start = dateutil.parser.parse(issue.fields.created)
    total = timedelta(0)
    for when, field, _, to_value in changes + [(now, None, None, None)]:
        if status in statuses and team in teams:
            total += weekday_time(stretch_start, when)
        if field == "status":
            status = to_value
        elif field == "Assigned Teams":
            teams = _teams(to_value)
        stretch_start = when
    return total


class JiraCustomFieldId(str, Enum):
    ASSIGNED_TEAMS = "customfield_12751"
    TEAM_ASSIGNMENT_TIMESTAMP = "customfield_28352"


class IssueTuple(NamedTuple):
    key: str
    assigned_team: str
    team_assignment_duration_hours: int

    @classmethod
    def from_jira_issue(
        cls, issue: Issue, counted_statuses: frozenset[str] = frozenset()
    ) -> IssueTuple:
        """
        Build IssueTuple object from Jira Issue object.

        :param issue: Jira issue object.
        :param counted_statuses: If set, only time spent in these statuses counts.
        :return: IssueTuple object.
        """
        assigned_team = (
            cls._get_first_value(issue, JiraCustomFieldId.ASSIGNED_TEAMS) or UNASSIGNED_LABEL
        )
        now = datetime.now(timezone.utc)
        if counted_statuses:
            # The team-assigned date counts every status, so the history is read from creation.
            elapsed = time_in_statuses(issue, counted_statuses, assigned_team, now)
            duration_hours = int(elapsed.total_seconds() / 3600)
        else:
            raw_timestamp = getattr(issue.fields, JiraCustomFieldId.TEAM_ASSIGNMENT_TIMESTAMP, None)
            if raw_timestamp is None:
                raw_timestamp = issue.fields.created
            duration_hours = weekday_hours(dateutil.parser.parse(raw_timestamp), now)

        return cls(
            key=issue.key,
            assigned_team=assigned_team,
            team_assignment_duration_hours=duration_hours,
        )

    @staticmethod
    def _get_first_value(issue: Issue, field_id: JiraCustomFieldId) -> Optional[str]:
        field_data = getattr(issue.fields, field_id)

        if isinstance(field_data, list) and len(field_data) > 0:
            values = [getattr(item, "value") for item in field_data]
            return values[0]

        if isinstance(field_data, str):
            return field_data

        return None

    def __eq__(self, other: Any) -> bool:
        return isinstance(other, self.__class__) and self.key == other.key

    def __hash__(self) -> int:
        return hash(self.key)


class JiraService:
    def __init__(self, jira_client: JiraClient) -> None:
        self.jira_client = jira_client

    def fetch_issues(
        self, query: str, counted_statuses: frozenset[str] = frozenset()
    ) -> list[IssueTuple]:
        """
        Fetch issues from Jira and transform it into consumable form.

        :param query: Jira query string.
        :param counted_statuses: If set, only time spent in these statuses counts.
        :return: list of IssueTuple representing found issues.
        """
        expand = "changelog" if counted_statuses else None
        jira_issues = self.jira_client.get_issues(query, expand=expand)
        return [IssueTuple.from_jira_issue(issue, counted_statuses) for issue in jira_issues]
