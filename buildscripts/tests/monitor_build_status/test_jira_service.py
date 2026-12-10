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


if __name__ == "__main__":
    unittest.main()
