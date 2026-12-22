"""Unit tests for buildscripts/engflow_invocation_cost.py."""

import json
import os
import tempfile
import unittest
from unittest.mock import MagicMock, patch

from typer.testing import CliRunner

from buildscripts import engflow_invocation_cost as under_test


def worker_time(pool: str, seconds: float) -> dict:
    """Build the part of an EngFlow profile worker_time event that the estimate reads."""
    return {
        "ph": "X",
        "cat": "worker_time",
        "name": "//some:target TestRunner abc",
        "dur": int(seconds * 1_000_000),
        "args": {"action_pool": pool},
    }


class TestBlendedRate(unittest.TestCase):
    def test_default_rate_blends_spot_and_on_demand(self):
        self.assertAlmostEqual(0.014, under_test.blended_usd_per_vcpu_hour())

    def test_rate_follows_the_module_variables(self):
        self.assertAlmostEqual(
            0.6,
            under_test.blended_usd_per_vcpu_hour(
                spot_usd_per_vcpu_hour=0.2, on_demand_usd_per_vcpu_hour=1.0, spot_fraction=0.5
            ),
        )


class TestSummarizeWorkerTime(unittest.TestCase):
    def test_sums_worker_time_per_pool(self):
        events = [
            worker_time("test_runner_arm64_2core", 1800),
            worker_time("test_runner_arm64_2core", 1800),
            worker_time("default", 3600),
        ]

        usage = under_test.summarize_worker_time(events)

        self.assertEqual(2, usage["test_runner_arm64_2core"].actions)
        self.assertAlmostEqual(3600, usage["test_runner_arm64_2core"].worker_seconds)
        self.assertEqual(1, usage["default"].actions)
        self.assertAlmostEqual(3600, usage["default"].worker_seconds)

    def test_ignores_events_that_are_not_worker_time(self):
        events = [
            {"ph": "X", "cat": "none", "name": "downloadBlob", "dur": 5_000_000, "args": {}},
            {"ph": "M", "name": "process_name", "args": {"name": "worker"}},
            {"ph": "X", "name": "execution_time", "dur": 5_000_000},
        ]

        self.assertEqual({}, under_test.summarize_worker_time(events))


class TestPoolCost(unittest.TestCase):
    def test_cost_scales_with_the_vcpus_of_the_pool(self):
        one_hour = under_test.PoolUsage(actions=1, worker_seconds=3600)

        self.assertAlmostEqual(0.014, under_test.pool_cost_usd("test_runner_arm64_1core", one_hour))
        self.assertAlmostEqual(0.028, under_test.pool_cost_usd("test_runner_arm64_2core", one_hour))
        self.assertAlmostEqual(0.056, under_test.pool_cost_usd("test_runner_arm64_4core", one_hour))

    def test_unknown_pool_is_priced_with_the_fallback_vcpus(self):
        one_hour = under_test.PoolUsage(actions=1, worker_seconds=3600)

        self.assertEqual(under_test.UNKNOWN_POOL_VCPUS, under_test.pool_vcpus("brand_new_pool"))
        self.assertAlmostEqual(
            0.014 * under_test.UNKNOWN_POOL_VCPUS,
            under_test.pool_cost_usd("brand_new_pool", one_hour),
        )


def build_metrics(remote: int) -> dict:
    """Build the BEP event that reports how many actions each runner executed."""
    return {
        "id": {"buildMetrics": {}},
        "buildMetrics": {
            "actionSummary": {
                "runnerCount": [
                    {"name": "total", "count": remote + 7},
                    {"name": "remote cache hit", "count": 5, "execKind": "Remote"},
                    {"name": "internal", "count": 2, "execKind": "Local"},
                    {"name": "remote", "count": remote, "execKind": "Remote"},
                ]
            }
        },
    }


STARTED = {"id": {"started": {}}, "started": {"uuid": "1111-2222"}}


class TestReadBep(unittest.TestCase):
    def _write_bep(self, events: list[dict]) -> str:
        handle = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
        self.addCleanup(os.unlink, handle.name)
        with handle:
            for event in events:
                handle.write(json.dumps(event) + "\n")
        return handle.name

    def test_reads_the_invocation_id_and_the_remote_action_count(self):
        path = self._write_bep(
            [STARTED, {"id": {"progress": {}}, "progress": {}}, build_metrics(18)]
        )

        bep = under_test.read_bep(path)

        self.assertEqual("1111-2222", bep.invocation_id)
        self.assertEqual(18, bep.remote_actions)

    def test_invocation_without_remote_actions_expects_none(self):
        metrics = build_metrics(0)
        metrics["buildMetrics"]["actionSummary"]["runnerCount"].pop()
        path = self._write_bep([STARTED, metrics])

        self.assertEqual(0, under_test.read_bep(path).remote_actions)

    def test_remote_action_count_is_unknown_without_build_metrics(self):
        # A bazel that was killed never writes its build metrics.
        path = self._write_bep([STARTED])

        bep = under_test.read_bep(path)

        self.assertEqual("1111-2222", bep.invocation_id)
        self.assertIsNone(bep.remote_actions)

    def test_missing_file_has_no_invocation(self):
        self.assertIsNone(under_test.read_bep("/nonexistent/build_events.json"))

    def test_bep_without_a_started_event_has_no_invocation(self):
        path = self._write_bep([{"id": {"progress": {}}, "progress": {}}])

        self.assertIsNone(under_test.read_bep(path))

    def test_truncated_line_is_skipped(self):
        path = self._write_bep([STARTED])
        with open(path, "a") as bep:
            bep.write('{"id": {"buildMetrics": {}}, "buildMetr')

        self.assertEqual("1111-2222", under_test.read_bep(path).invocation_id)


class TestFetchTraceEvents(unittest.TestCase):
    def _response(self, status_code: int, body: dict | None = None) -> MagicMock:
        response = MagicMock()
        response.status_code = status_code
        response.json.return_value = body
        return response

    def test_requests_the_profile_of_the_invocation(self):
        session = MagicMock()
        session.get.return_value = self._response(200, {"traceEvents": [{"ph": "M"}]})

        events = under_test.fetch_trace_events(session, "1111-2222", sleep=lambda _: None)

        self.assertEqual([{"ph": "M"}], events)
        self.assertEqual(
            "https://sodalite.cluster.engflow.com/api/profiling/v1/instances/default/invocations/1111-2222",
            session.get.call_args.args[0],
        )

    def test_retries_until_the_profile_is_served(self):
        session = MagicMock()
        session.get.side_effect = [
            self._response(404),
            self._response(200, {"traceEvents": []}),
        ]

        self.assertEqual(
            [], under_test.fetch_trace_events(session, "1111-2222", sleep=lambda _: None)
        )
        self.assertEqual(2, session.get.call_count)

    def test_gives_up_after_the_last_attempt(self):
        session = MagicMock()
        session.get.return_value = self._response(403)

        with self.assertRaises(under_test.ProfileUnavailable):
            under_test.fetch_trace_events(session, "1111-2222", sleep=lambda _: None)
        self.assertEqual(under_test.FETCH_ATTEMPTS, session.get.call_count)


class TestFetchInvocationUsage(unittest.TestCase):
    def _fetch(self, profiles: list[list[dict]], remote_actions: int | None):
        """Fetch the usage of an invocation whose profile grows through `profiles`."""
        remaining = list(profiles)
        sleeps: list[float] = []
        usage = under_test.fetch_invocation_usage(
            MagicMock(),
            under_test.BepInfo("1111-2222", remote_actions),
            fetch=lambda session, invocation_id: remaining.pop(0),
            sleep=sleeps.append,
        )
        return usage, sleeps

    def test_complete_profile_is_fetched_once(self):
        usage, sleeps = self._fetch([[worker_time("default", 60), worker_time("default", 60)]], 2)

        self.assertEqual(2, usage.pools["default"].actions)
        self.assertEqual(2, usage.expected_actions)
        self.assertEqual([], sleeps)

    def test_waits_for_engflow_to_record_the_last_actions(self):
        # EngFlow adds the actions that finished last to the profile after the invocation ends.
        early = [worker_time("default", 60)]
        settled = early + [worker_time("default", 600)]

        usage, sleeps = self._fetch([early, early, settled], 2)

        self.assertEqual(2, usage.pools["default"].actions)
        self.assertAlmostEqual(660, usage.pools["default"].worker_seconds)
        self.assertEqual([under_test.PROFILE_POLL_SECONDS] * 2, sleeps)

    def test_more_recorded_actions_than_bazel_counted_is_complete(self):
        # Retries and the remote half of dynamically scheduled actions add worker time.
        usage, sleeps = self._fetch([[worker_time("default", 60)] * 3], 2)

        self.assertEqual(3, usage.pools["default"].actions)
        self.assertEqual([], sleeps)

    def test_gives_up_waiting_and_keeps_the_partial_profile(self):
        early = [worker_time("default", 60)]

        usage, sleeps = self._fetch([early] * under_test.PROFILE_FETCHES, 2)

        self.assertEqual(1, usage.pools["default"].actions)
        self.assertEqual(2, usage.expected_actions)
        self.assertEqual(under_test.PROFILE_FETCHES - 1, len(sleeps))

    def test_unknown_remote_action_count_does_not_wait(self):
        usage, sleeps = self._fetch([[worker_time("default", 60)]], None)

        self.assertEqual(1, usage.pools["default"].actions)
        self.assertIsNone(usage.expected_actions)
        self.assertEqual([], sleeps)


LABEL = "//jstests/suites/dino:change_streams"


def configuration(config_id: str, cpu: str) -> dict:
    """Build the BEP event that describes a build configuration."""
    return {
        "id": {"configuration": {"id": config_id}},
        "configuration": {"mnemonic": f"{cpu}-opt", "platformName": cpu, "cpu": cpu},
    }


def configured(label: str, size: str) -> dict:
    """Build the BEP event that records the size of a test target."""
    return {
        "id": {"targetConfigured": {"label": label}},
        "configured": {"targetKind": "_resmoke_test rule", "testSize": size},
    }


def test_result(
    label: str,
    setup: float,
    execution: float,
    upload: float,
    shard: int = 1,
    attempt: int = 1,
    config_id: str = "arm",
    strategy: str = "remote",
    **result_fields,
) -> dict:
    """Build the BEP event bazel writes for one attempt of one shard of a test."""
    return {
        "id": {
            "testResult": {
                "label": label,
                "run": 1,
                "shard": shard,
                "attempt": attempt,
                "configuration": {"id": config_id},
            }
        },
        "testResult": {
            "status": "PASSED",
            "executionInfo": {
                "strategy": strategy,
                "timingBreakdown": {
                    "name": "totalTime",
                    "time": f"{setup + execution + upload + 5:.3f}s",
                    "child": [
                        {"name": "parseTime", "time": "0.013s"},
                        {"name": "queueTime", "time": "4.000s"},
                        {"name": "uploadTime", "time": f"{upload:.3f}s"},
                        {"name": "setupTime", "time": f"{setup:.3f}s"},
                        {"name": "executionWallTime", "time": f"{execution:.3f}s"},
                        {"name": "processOutputsTime", "time": "0.987s"},
                    ],
                },
            },
            **result_fields,
        },
    }


class TestTargetCostFromBep(unittest.TestCase):
    def _write_bep(self, events: list[dict]) -> str:
        handle = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
        self.addCleanup(os.unlink, handle.name)
        with handle:
            for event in events:
                handle.write(json.dumps(event) + "\n")
        return handle.name

    def _cost(self, events: list[dict], label: str = LABEL):
        return under_test.target_cost_from_bep(self._write_bep(events), label)

    def test_prices_the_time_every_shard_held_a_worker(self):
        cost = self._cost(
            [
                configuration("arm", "aarch64"),
                configured(LABEL, "MEDIUM"),
                test_result(LABEL, setup=100, execution=1600, upload=100, shard=1),
                test_result(LABEL, setup=100, execution=1600, upload=100, shard=2),
            ]
        )

        # Two shards of 1800 seconds in the 1 vCPU pool; time spent queued holds no worker.
        self.assertAlmostEqual(1.0, cost.worker_hours)
        self.assertAlmostEqual(0.014, cost.usd_per_worker_hour)
        self.assertAlmostEqual(0.014, cost.estimated_usd)

    def test_rate_of_a_worker_hour_scales_with_the_vcpus_of_the_pool(self):
        for size, vcpus in (("SMALL", 1), ("MEDIUM", 1), ("LARGE", 2), ("ENORMOUS", 4)):
            with self.subTest(size=size):
                cost = self._cost(
                    [
                        configuration("arm", "aarch64"),
                        configured(LABEL, size),
                        test_result(LABEL, setup=0, execution=3600, upload=0),
                    ]
                )

                self.assertAlmostEqual(0.014 * vcpus, cost.usd_per_worker_hour)
                self.assertAlmostEqual(0.014 * vcpus, cost.estimated_usd)

    def test_x86_tests_are_priced_with_the_x86_pools(self):
        cost = self._cost(
            [
                configuration("x86", "k8"),
                configured(LABEL, "ENORMOUS"),
                test_result(LABEL, setup=0, execution=3600, upload=0, config_id="x86"),
            ]
        )

        # The largest x86 pool has 2 vCPUs where the largest arm64 one has 4.
        self.assertAlmostEqual(0.028, cost.estimated_usd)

    def test_retried_attempts_are_all_priced(self):
        cost = self._cost(
            [
                configuration("arm", "aarch64"),
                configured(LABEL, "MEDIUM"),
                test_result(LABEL, setup=0, execution=1800, upload=0, attempt=1),
                test_result(LABEL, setup=0, execution=1800, upload=0, attempt=2),
            ]
        )

        self.assertAlmostEqual(1.0, cost.worker_hours)

    def test_cached_and_local_results_cost_nothing(self):
        cost = self._cost(
            [
                configuration("arm", "aarch64"),
                configured(LABEL, "MEDIUM"),
                test_result(LABEL, 0, 3600, 0, shard=1, strategy="remote cache hit"),
                test_result(LABEL, 0, 3600, 0, shard=2, cachedLocally=True),
                test_result(LABEL, 0, 3600, 0, shard=3, strategy="linux-sandbox"),
            ]
        )

        self.assertEqual(0, cost.worker_hours)
        self.assertEqual(0, cost.estimated_usd)

    def test_only_the_results_of_the_target_are_priced(self):
        other = "//jstests/suites/dino:change_streams_v1"
        cost = self._cost(
            [
                configuration("arm", "aarch64"),
                configured(LABEL, "MEDIUM"),
                configured(other, "ENORMOUS"),
                test_result(LABEL, setup=0, execution=3600, upload=0),
                test_result(other, setup=0, execution=3600, upload=0),
            ]
        )

        self.assertAlmostEqual(1.0, cost.worker_hours)
        self.assertAlmostEqual(0.014, cost.estimated_usd)

    def test_target_whose_pool_is_unknown_has_no_cost(self):
        events = [
            configuration("ppc", "ppc"),
            configured(LABEL, "MEDIUM"),
            test_result(LABEL, setup=0, execution=3600, upload=0, config_id="ppc"),
        ]

        self.assertIsNone(self._cost(events))
        # The size of the target is never recorded when bazel is killed before configuring it.
        self.assertIsNone(self._cost([configuration("arm", "aarch64")]))

    def test_missing_file_has_no_cost(self):
        self.assertIsNone(under_test.target_cost_from_bep("/nonexistent/build_events.json", LABEL))

    def test_external_metadata_carries_the_estimate_and_its_inputs(self):
        cost = under_test.TargetCost(worker_hours=2.4, usd_per_worker_hour=0.157)

        self.assertEqual(
            {"estimated_cost_usd": 0.3768, "worker_hours": 2.4, "rate_usd_per_worker_hour": 0.157},
            cost.external_metadata(),
        )


class TestFormatReport(unittest.TestCase):
    def test_reports_the_total_and_each_pool(self):
        invocations = [
            under_test.InvocationUsage(
                "build-uuid", {"default": under_test.PoolUsage(actions=10, worker_seconds=3600)}
            ),
            under_test.InvocationUsage(
                "test-uuid",
                {
                    "test_runner_arm64_2core": under_test.PoolUsage(
                        actions=4, worker_seconds=2 * 3600
                    ),
                    "test_runner_arm64_1core": under_test.PoolUsage(actions=2, worker_seconds=3600),
                },
            ),
        ]

        report = under_test.format_report(invocations)
        lines = report.splitlines()

        # 1 + 4 + 1 = 6 vCPU-hours at $0.014.
        self.assertIn("$0.08", lines[0])
        self.assertIn("6.0 vCPU-hours", lines[0])
        self.assertIn("$0.014", lines[0])
        self.assertIn("70% spot at $0.011", lines[0])
        self.assertIn("30% on demand at $0.021", lines[0])
        self.assertIn("build-uuid", report)
        self.assertIn("test-uuid", report)
        # Pools are listed most expensive first within an invocation.
        self.assertLess(
            report.index("test_runner_arm64_2core"), report.index("test_runner_arm64_1core")
        )

    def test_reports_pools_priced_with_the_fallback(self):
        invocations = [
            under_test.InvocationUsage(
                "uuid", {"brand_new_pool": under_test.PoolUsage(actions=1, worker_seconds=3600)}
            )
        ]

        self.assertIn("brand_new_pool", under_test.format_report(invocations).splitlines()[-1])

    def test_reports_an_invocation_engflow_has_not_finished_recording(self):
        invocations = [
            under_test.InvocationUsage(
                "uuid",
                {"default": under_test.PoolUsage(actions=15, worker_seconds=3600)},
                expected_actions=18,
            )
        ]

        report = under_test.format_report(invocations)

        self.assertIn("15 of 18 remote actions", report)
        self.assertIn("at least $0.01", report.splitlines()[0])

    def test_complete_invocation_is_not_reported_as_a_lower_bound(self):
        invocations = [
            under_test.InvocationUsage(
                "uuid",
                {"default": under_test.PoolUsage(actions=18, worker_seconds=3600)},
                expected_actions=18,
            )
        ]

        report = under_test.format_report(invocations)

        self.assertNotIn("at least", report)
        self.assertNotIn("remote actions", report)

    def test_invocation_without_remote_actions_costs_nothing(self):
        report = under_test.format_report([under_test.InvocationUsage("uuid", {})])

        self.assertIn("$0.00", report.splitlines()[0])


class TestEvergreenCostReport(unittest.TestCase):
    def test_sums_the_cost_and_worker_hours_of_every_invocation(self):
        spend = {
            "build-uuid": under_test.InvocationSpend(estimated_cost_usd=0.5, worker_hours=1.0),
            "test-uuid": under_test.InvocationSpend(estimated_cost_usd=2.5, worker_hours=2.0),
        }

        report = under_test.evergreen_cost_report(spend, execution=3)

        self.assertEqual(
            {
                "execution": 3,
                "engflow_invocation_ids": ["build-uuid", "test-uuid"],
                "estimated_cost_usd": 3.0,
                "worker_hours": 3.0,
                "rate_usd_per_worker_hour": 1.0,
            },
            report,
        )

    def test_invocations_without_remote_execution_cost_nothing(self):
        spend = under_test.invocation_spend(
            under_test.InvocationUsage("uuid", {}, expected_actions=0)
        )

        report = under_test.evergreen_cost_report({"uuid": spend}, execution=0)

        self.assertEqual(0, report["estimated_cost_usd"])
        self.assertEqual(0.0, report["rate_usd_per_worker_hour"])

    def test_names_only_as_many_invocations_as_evergreen_accepts(self):
        spend = {
            f"uuid-{number}": under_test.InvocationSpend(estimated_cost_usd=1.0, worker_hours=1.0)
            for number in range(under_test.MAX_REPORTED_INVOCATION_IDS + 2)
        }

        report = under_test.evergreen_cost_report(spend, execution=0)

        # The latest invocations are named, and the amounts still cover every invocation.
        self.assertEqual(
            under_test.MAX_REPORTED_INVOCATION_IDS, len(report["engflow_invocation_ids"])
        )
        self.assertEqual("uuid-2", report["engflow_invocation_ids"][0])
        self.assertEqual(under_test.MAX_REPORTED_INVOCATION_IDS + 2, report["estimated_cost_usd"])

    def test_report_is_posted_to_the_tasks_engflow_cost_route(self):
        evg_api = MagicMock()
        evg_api._create_url.side_effect = lambda path: f"https://evergreen/rest/v2{path}"
        evg_api._call_api.return_value.json.return_value = {"outcome": "success", "reason": ""}
        report = {"execution": 0, "estimated_cost_usd": 1.5}

        reason = under_test.report_to_evergreen(evg_api, "task_1", report)

        self.assertEqual("", reason)
        evg_api._call_api.assert_called_once_with(
            "https://evergreen/rest/v2/task/task_1/engflow_cost",
            method="POST",
            data=json.dumps(report),
        )

    def test_returns_the_reason_evergreen_ignored_the_report(self):
        evg_api = MagicMock()
        evg_api._call_api.return_value.json.return_value = {
            "outcome": "success",
            "reason": "completion is for execution 0 but the task is on execution 1",
        }

        self.assertIn("execution 1", under_test.report_to_evergreen(evg_api, "task_1", {}))


class TestInvocationSpend(unittest.TestCase):
    def test_prices_each_pool_by_its_vcpus(self):
        spend = under_test.invocation_spend(
            under_test.InvocationUsage(
                "uuid",
                {
                    "default": under_test.PoolUsage(actions=10, worker_seconds=3600),
                    "test_runner_arm64_2core": under_test.PoolUsage(actions=4, worker_seconds=7200),
                },
            )
        )

        # 1 vCPU-hour in the default pool and 2 worker-hours x 2 vCPUs: 5 vCPU-hours.
        self.assertAlmostEqual(5 * under_test.blended_usd_per_vcpu_hour(), spend.estimated_cost_usd)
        self.assertAlmostEqual(3.0, spend.worker_hours)


class TestRecordTaskSpend(unittest.TestCase):
    def setUp(self):
        self.spend_file = os.path.join(self.enterContext(tempfile.TemporaryDirectory()), "spend")

    @staticmethod
    def _invocation(invocation_id, worker_seconds):
        return under_test.InvocationUsage(
            invocation_id,
            {"default": under_test.PoolUsage(actions=1, worker_seconds=worker_seconds)},
        )

    def _record(self, task_id, execution, *invocations):
        return under_test.record_task_spend(self.spend_file, task_id, execution, list(invocations))

    def test_later_commands_of_a_task_add_to_what_earlier_ones_recorded(self):
        # A task such as hydrate_bazel_profile_fastbuild runs bazel_compile.sh twice. Evergreen
        # replaces the task's cost with every report, so the second one must hold both.
        self._record("task_1", 0, self._invocation("compile", 3600))

        spend = self._record("task_1", 0, self._invocation("compiledb", 0))

        self.assertEqual(["compile", "compiledb"], list(spend))
        report = under_test.evergreen_cost_report(spend, execution=0)
        self.assertEqual(["compile", "compiledb"], report["engflow_invocation_ids"])
        self.assertEqual(1.0, report["worker_hours"])
        self.assertEqual(
            round(under_test.blended_usd_per_vcpu_hour(), 4), report["estimated_cost_usd"]
        )

    def test_an_invocation_recorded_again_is_not_counted_twice(self):
        self._record("task_1", 0, self._invocation("uuid", 1800))

        spend = self._record("task_1", 0, self._invocation("uuid", 3600))

        self.assertEqual(["uuid"], list(spend))
        self.assertAlmostEqual(1.0, spend["uuid"].worker_hours)

    def test_the_spend_of_another_task_in_the_same_directory_is_dropped(self):
        self._record("task_1", 0, self._invocation("previous-task", 3600))

        spend = self._record("task_2", 0, self._invocation("uuid", 1800))

        self.assertEqual(["uuid"], list(spend))

    def test_the_spend_of_another_execution_of_the_task_is_dropped(self):
        self._record("task_1", 0, self._invocation("first-execution", 3600))

        spend = self._record("task_1", 1, self._invocation("uuid", 1800))

        self.assertEqual(["uuid"], list(spend))

    def test_an_unreadable_file_counts_as_nothing_recorded(self):
        for content in ("", "{", "[]", '{"task_id": "task_1", "execution": 0}'):
            with self.subTest(content=content):
                with open(self.spend_file, "w") as file:
                    file.write(content)

                spend = self._record("task_1", 0, self._invocation("uuid", 1800))

                self.assertEqual(["uuid"], list(spend))


class TestReportToEvergreenCommand(unittest.TestCase):
    """Run the command the way a task does: once after each of its bazel commands."""

    def setUp(self):
        self.dir = self.enterContext(tempfile.TemporaryDirectory())
        self.evg_api = MagicMock()
        self.evg_api._create_url.side_effect = lambda path: path
        self.evg_api._call_api.return_value.json.return_value = {}
        self.enterContext(patch.object(under_test, "make_evergreen_api", return_value=self.evg_api))
        self.enterContext(patch.object(under_test, "make_session", return_value=MagicMock()))
        # Every remote action holds a 1 vCPU worker for an hour.
        self.enterContext(
            patch.object(
                under_test,
                "fetch_invocation_usage",
                side_effect=lambda session, bep: under_test.InvocationUsage(
                    bep.invocation_id,
                    {
                        "default": under_test.PoolUsage(
                            bep.remote_actions, 3600 * bep.remote_actions
                        )
                    },
                    expected_actions=bep.remote_actions,
                ),
            )
        )

    def _bep(self, invocation_id: str, remote_actions: int) -> str:
        path = os.path.join(self.dir, f"{invocation_id}.json")
        with open(path, "w") as bep:
            for event in (
                {"id": {"started": {}}, "started": {"uuid": invocation_id}},
                build_metrics(remote_actions),
            ):
                bep.write(json.dumps(event) + "\n")
        return path

    def _capture(self, name: str, **overrides) -> None:
        directory = os.path.join(self.dir, "captures")
        os.makedirs(directory, exist_ok=True)
        with open(os.path.join(directory, f"{name}.json"), "w") as file:
            json.dump(
                {
                    "task_id": "task_1",
                    "execution": 0,
                    "endpoint": "sodalite.cluster.engflow.com",
                    "status": "complete",
                    "sent_bytes": 1_000_000_000,
                    "received_bytes": 4_000_000_000,
                    **overrides,
                },
                file,
            )

    def _report(self, task_id: str, *beps: str, execution: int = 0, rate: str = ""):
        args = ["--report-to-evergreen", "--task-id", task_id, "--execution", str(execution)]
        args += ["--task-spend-file", os.path.join(self.dir, "spend.json")]
        for bep in beps:
            args += ["--build-events-file", bep]
        if rate:
            args += [
                "--elb-captures-dir",
                os.path.join(self.dir, "captures"),
                "--elb-usd-per-gb",
                rate,
            ]
        return CliRunner().invoke(under_test.app, args)

    def _last_report(self) -> dict:
        return json.loads(self.evg_api._call_api.call_args.kwargs["data"])

    def test_each_report_of_a_task_holds_the_spend_of_its_earlier_commands(self):
        hour = round(under_test.blended_usd_per_vcpu_hour(), 4)

        result = self._report("task_1", self._bep("compile", 2))
        self.assertEqual(0, result.exit_code, result.output)
        self.assertEqual(["compile"], self._last_report()["engflow_invocation_ids"])
        self.assertEqual(
            round(2 * under_test.blended_usd_per_vcpu_hour(), 4),
            self._last_report()["estimated_cost_usd"],
        )

        # The second command executed nothing remotely. Its report replaces the task's cost in
        # Evergreen, so it must still hold what the first command spent.
        result = self._report("task_1", self._bep("compiledb", 0))
        self.assertEqual(0, result.exit_code, result.output)
        self.assertEqual(["compile", "compiledb"], self._last_report()["engflow_invocation_ids"])
        self.assertEqual(2.0, self._last_report()["worker_hours"])
        self.assertEqual(hour, self._last_report()["rate_usd_per_worker_hour"])
        self.assertEqual("/task/task_1/engflow_cost", self.evg_api._call_api.call_args.args[0])

    def test_a_report_that_evergreen_did_not_take_is_made_up_for_by_the_next(self):
        self.evg_api._call_api.side_effect = RuntimeError("503")
        result = self._report("task_1", self._bep("build", 1))
        self.assertEqual(1, result.exit_code, result.output)

        self.evg_api._call_api.side_effect = None
        result = self._report("task_1", self._bep("test", 3))

        self.assertEqual(0, result.exit_code, result.output)
        self.assertEqual(["build", "test"], self._last_report()["engflow_invocation_ids"])
        self.assertEqual(4.0, self._last_report()["worker_hours"])

    def test_the_next_task_in_the_same_directory_starts_from_nothing(self):
        self._report("task_1", self._bep("previous-task", 5))

        result = self._report("task_2", self._bep("build", 1))

        self.assertEqual(0, result.exit_code, result.output)
        self.assertEqual(["build"], self._last_report()["engflow_invocation_ids"])
        self.assertEqual(1.0, self._last_report()["worker_hours"])

    def test_combines_compute_and_complete_transfer_without_counting_repeated_reports(self):
        self._capture("build")
        self._capture("incomplete", status="size_limit")
        self._capture("other-task", task_id="task_2")
        self._capture("prior-execution", execution=1)
        self._capture("wrong-endpoint", endpoint="not-sodalite.example")
        self._capture("invalid", received_bytes=True)
        hour = under_test.blended_usd_per_vcpu_hour()

        result = self._report("task_1", self._bep("compile", 1), rate="0.006")
        self.assertEqual(0, result.exit_code, result.output)
        self.assertIn("Estimated EngFlow ELB transfer spend: $0.030000", result.output)
        self.assertEqual(round(hour + 0.03, 4), self._last_report()["estimated_cost_usd"])
        self.assertEqual(round(hour, 4), self._last_report()["rate_usd_per_worker_hour"])

        # The run phase adds its new capture even though it has no BEP.
        self._capture("run", sent_bytes=0, received_bytes=2_000_000_000)
        for _ in range(2):
            result = self._report("task_1", rate="0.006")
            self.assertEqual(0, result.exit_code, result.output)
            report = self._last_report()
            self.assertEqual(round(hour + 0.042, 4), report["estimated_cost_usd"])
            self.assertEqual(["compile"], report["engflow_invocation_ids"])
            self.assertEqual(1.0, report["worker_hours"])

    def test_reporting_only_transfer_still_works_without_a_compute_profile(self):
        self._capture("build")
        with patch.object(under_test, "make_session", return_value=None):
            result = self._report("task_1", self._bep("compile", 1), rate="0.006")
        self.assertEqual(0, result.exit_code, result.output)
        self.assertEqual(0.03, self._last_report()["estimated_cost_usd"])
        self.assertEqual(0.0, self._last_report()["worker_hours"])

    def test_missing_or_invalid_transfer_price_keeps_the_compute_estimate(self):
        self._capture("build")
        for rate in ("", "nan", "-0.01", "not-a-rate"):
            with self.subTest(rate=rate):
                result = self._report("task_1", self._bep("compile", 1), rate=rate)
                self.assertEqual(0, result.exit_code, result.output)
                self.assertEqual(
                    round(under_test.blended_usd_per_vcpu_hour(), 4),
                    self._last_report()["estimated_cost_usd"],
                )


if __name__ == "__main__":
    unittest.main()
