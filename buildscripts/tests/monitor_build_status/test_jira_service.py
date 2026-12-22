import unittest
from datetime import datetime, timedelta, timezone
from unittest.mock import MagicMock, patch

import buildscripts.monitor_build_status.jira_service as under_test


class TestBfIssue(unittest.TestCase):
    def setUp(self):
        self.fake_now = datetime(2024, 8, 7, 12, 0, 0, tzinfo=timezone.utc)  # a Wednesday
        self.assignment_timestamp = "Tue, 6 Aug 2024 12:00:00 +0000"  # 1 day before fake_now

    def test_parse_assigned_team_from_jira_issue(self):
        team_name = "Team Name"
        jira_issue_1 = MagicMock(
            fields=MagicMock(
                customfield_12751=[MagicMock(value=team_name)],
                customfield_28352=self.assignment_timestamp,
            )
        )
        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = self.fake_now
            bf_issue = under_test.IssueTuple.from_jira_issue(jira_issue_1)
        self.assertEqual(bf_issue.assigned_team, team_name)

        jira_issue_2 = MagicMock(
            fields=MagicMock(
                customfield_12751=[],
                customfield_28352=self.assignment_timestamp,
            )
        )
        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = self.fake_now
            bf_issue = under_test.IssueTuple.from_jira_issue(jira_issue_2)
        self.assertEqual(bf_issue.assigned_team, under_test.UNASSIGNED_LABEL)

        jira_issue_3 = MagicMock(fields=MagicMock(customfield_28352=self.assignment_timestamp))
        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = self.fake_now
            bf_issue = under_test.IssueTuple.from_jira_issue(jira_issue_3)
        self.assertEqual(bf_issue.assigned_team, under_test.UNASSIGNED_LABEL)

    def test_parse_team_assignment_duration(self):
        # Timestamp 48 hours before fake_now
        assignment_ts = "Mon, 5 Aug 2024 12:00:00 +0000"
        jira_issue = MagicMock(
            fields=MagicMock(
                customfield_12751=[MagicMock(value="Team A")],
                customfield_28352=assignment_ts,
            )
        )
        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = self.fake_now
            bf_issue = under_test.IssueTuple.from_jira_issue(jira_issue)
        self.assertEqual(bf_issue.team_assignment_duration_hours, 48)

    def test_null_duration_field_falls_back_to_created_time(self):
        created = datetime(2024, 8, 5, 12, 0, 0, tzinfo=timezone.utc)
        fake_now = created + timedelta(days=3)

        jira_issue = MagicMock(
            fields=MagicMock(
                customfield_12751=[MagicMock(value="Team A")],
                customfield_28352=None,
                created="Mon, 5 Aug 2024 12:00:00 +0000",
            )
        )

        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = fake_now
            bf_issue = under_test.IssueTuple.from_jira_issue(jira_issue)

        self.assertEqual(bf_issue.team_assignment_duration_hours, 3 * 24)


def utc(day: int, hour: int = 0) -> datetime:
    """A time in August 2024, when the 2nd is a Friday and the 5th a Monday."""
    return datetime(2024, 8, day, hour, tzinfo=timezone.utc)


class TestWeekdayHours(unittest.TestCase):
    def test_weekdays_count_in_full(self):
        self.assertEqual(under_test.weekday_hours(utc(6, 12), utc(8, 12)), 48)

    def test_the_weekend_is_left_out(self):
        # Friday noon to Monday noon: 72 hours, 67 of them weekend.
        self.assertEqual(under_test.weekday_hours(utc(2, 12), utc(5, 12)), 5)

    def test_time_inside_the_weekend_counts_nothing(self):
        self.assertEqual(under_test.weekday_hours(utc(3, 9), utc(4, 20)), 0)

    def test_the_weekend_runs_friday_13_to_monday_08_utc(self):
        friday_13_utc = utc(2, 13)
        monday_08_utc = utc(5, 8)
        self.assertEqual(under_test.weekday_hours(friday_13_utc, monday_08_utc), 0)
        self.assertEqual(under_test.weekday_hours(utc(2, 12), friday_13_utc), 1)
        self.assertEqual(under_test.weekday_hours(monday_08_utc, utc(5, 9)), 1)

    def test_other_time_zones_are_read_as_the_same_moment(self):
        sydney = timezone(timedelta(hours=10))
        self.assertEqual(under_test.weekday_hours(utc(2, 12).astimezone(sydney), utc(2, 13)), 1)

    def test_every_weekend_in_the_span_is_left_out(self):
        # Two weeks, Monday 08:00 to Monday 08:00: 336 hours, two 67-hour weekends.
        self.assertEqual(under_test.weekday_hours(utc(5, 8), utc(19, 8)), 336 - 2 * 67)

    def test_a_start_inside_the_weekend_counts_from_monday(self):
        self.assertEqual(under_test.weekday_hours(utc(4, 10), utc(5, 10)), 2)

    def test_an_end_before_the_start_counts_nothing(self):
        self.assertEqual(under_test.weekday_hours(utc(8), utc(6)), 0)

    def test_a_grace_period_that_spans_a_weekend_runs_into_the_next_week(self):
        # Assigned Thursday noon: 48 weekday hours land the following Tuesday at 07:00.
        self.assertEqual(under_test.weekday_hours(utc(1, 12), utc(6, 7)), 48)
        self.assertEqual(under_test.weekday_hours(utc(1, 12), utc(6, 6)), 47)


class TestTimeInTriage(unittest.TestCase):
    """Only weekday time spent in the counted statuses counts, added up over every visit."""

    TRIAGE = frozenset({"Needs Triage", "App Team Review"})
    NOW = datetime(2024, 8, 9, 12, 0, 0, tzinfo=timezone.utc)  # a Friday

    @staticmethod
    def move(when, from_status, to_status, field="status"):
        item = MagicMock(field=field, fromString=from_status, toString=to_status)
        return MagicMock(created=when, items=[item])

    def reassign(self, when, from_teams, to_teams):
        return self.move(when, from_teams, to_teams, field="Assigned Teams")

    def issue(self, *histories, status="Needs Triage", created="2024-08-01T12:00:00+0000"):
        return MagicMock(
            fields=MagicMock(
                customfield_12751=[MagicMock(value="Team A")],
                customfield_28352=None,
                created=created,  # Thursday the week before
                status=MagicMock(),
            ),
            changelog=MagicMock(histories=list(histories)),
            **{"fields.status.name": status},
        )

    def hours(self, issue, counted):
        with patch("buildscripts.monitor_build_status.jira_service.datetime") as mock_dt:
            mock_dt.now.return_value = self.NOW
            return under_test.IssueTuple.from_jira_issue(
                issue, counted
            ).team_assignment_duration_hours

    def test_never_moved_counts_its_whole_age(self):
        self.assertEqual(self.hours(self.issue(), self.TRIAGE), 125)  # Thu to next Fri

    def test_reopened_ticket_keeps_its_earlier_triage_time(self):
        issue = self.issue(
            self.move("2024-08-02T12:00:00+0000", "Needs Triage", "Closed"),  # 24h in triage
            self.move("2024-08-08T12:00:00+0000", "Closed", "Needs Triage"),  # 24h more
        )
        self.assertEqual(self.hours(issue, self.TRIAGE), 48)

    def test_time_parked_outside_triage_does_not_count(self):
        issue = self.issue(
            self.move("2024-08-01T13:00:00+0000", "Needs Triage", "App Team Review"),
            self.move("2024-08-01T14:00:00+0000", "App Team Review", "Waiting for Fix"),
            self.move("2024-08-09T11:00:00+0000", "Waiting for Fix", "App Team Review"),
        )
        self.assertEqual(self.hours(issue, self.TRIAGE), 3)  # 1h + 1h + 1h

    def test_moving_between_triage_statuses_keeps_counting(self):
        issue = self.issue(self.move("2024-08-08T12:00:00+0000", "Needs Triage", "App Team Review"))
        self.assertEqual(self.hours(issue, self.TRIAGE), 125)

    def test_weekends_are_left_out_of_each_stretch(self):
        # Fri 10:00 to Mon 10:00 UTC is 72h; the weekend window (Fri 13:00 to Mon 08:00) is 67h.
        issue = self.issue(
            self.move("2024-08-05T10:00:00+0000", "Needs Triage", "Closed"),
            status="Closed",
            created="2024-08-02T10:00:00+0000",
        )
        self.assertEqual(self.hours(issue, self.TRIAGE), 5)

    def test_only_time_with_the_current_team_counts(self):
        issue = self.issue(self.reassign("2024-08-08T12:00:00+0000", "Team B", "Team A"))
        self.assertEqual(self.hours(issue, self.TRIAGE), 24)  # Thu to Fri with Team A

    def test_time_with_the_team_adds_up_over_every_visit(self):
        issue = self.issue(
            self.reassign("2024-08-01T12:00:00+0000", None, "Team A"),
            self.reassign("2024-08-02T12:00:00+0000", "Team A", "Team B"),  # 24h with A
            self.reassign("2024-08-08T12:00:00+0000", "Team B", "Team A"),  # 24h more
        )
        self.assertEqual(self.hours(issue, self.TRIAGE), 48)

    def test_a_shared_ticket_counts_while_its_team_is_one_of_several(self):
        issue = self.issue(self.reassign("2024-08-08T12:00:00+0000", "Team B", "Team B,Team A"))
        self.assertEqual(self.hours(issue, self.TRIAGE), 24)

    def test_the_team_assigned_date_does_not_cut_off_earlier_visits(self):
        issue = self.issue(
            self.reassign("2024-08-01T12:00:00+0000", None, "Team A"),
            self.reassign("2024-08-02T12:00:00+0000", "Team A", "Team B"),  # 24h with A
            self.reassign("2024-08-08T12:00:00+0000", "Team B", "Team A"),  # 24h more
        )
        issue.fields.customfield_28352 = "2024-08-08T12:00:00+0000"
        self.assertEqual(self.hours(issue, self.TRIAGE), 48)

    def test_team_and_status_both_have_to_match(self):
        issue = self.issue(
            self.reassign("2024-08-05T12:00:00+0000", "Team B", "Team A"),
            self.move("2024-08-06T12:00:00+0000", "Needs Triage", "Closed"),  # 24h with A
            self.move("2024-08-08T12:00:00+0000", "Closed", "Needs Triage"),  # 24h more
        )
        self.assertEqual(self.hours(issue, self.TRIAGE), 48)

    def test_without_counted_statuses_history_is_ignored(self):
        issue = self.issue(self.move("2024-08-02T12:00:00+0000", "Needs Triage", "Closed"))
        self.assertEqual(self.hours(issue, frozenset()), 125)

    def test_fetch_asks_for_history_only_when_needed(self):
        client = MagicMock()
        client.get_issues.return_value = []
        under_test.JiraService(client).fetch_issues("q")
        client.get_issues.assert_called_with("q", expand=None)
        under_test.JiraService(client).fetch_issues("q", self.TRIAGE)
        client.get_issues.assert_called_with("q", expand="changelog")


if __name__ == "__main__":
    unittest.main()
