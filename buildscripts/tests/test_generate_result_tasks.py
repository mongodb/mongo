"""Unit tests for buildscripts/generate_result_tasks.py query construction."""

import json
import os
import tempfile
import unittest
from unittest import mock

from buildscripts import generate_result_tasks as g

INCOMPATIBLE = "incompatible_with_bazel_remote_test"

FAKE_CODEOWNERS = {
    "//x": ["10gen/x"],
}
FAKE_ASSIGNMENT_TAGS = {
    "10gen/x": "assigned_to_jira_team_x",
}


class TestBuildTagQuery(unittest.TestCase):
    def test_rbe_excludes_incompatible(self):
        q = g._build_tag_query(["ci-default"], "//...", local_exec=False)
        # RBE subtracts the incompatible-tagged set and never intersects with it.
        self.assertIn(f"- (attr(tags, '\\b{INCOMPATIBLE}", q)
        self.assertNotIn("^", q)

    def test_local_exec_intersects_incompatible(self):
        q = g._build_tag_query(["ci-default"], "//...", local_exec=True)
        # Local exec keeps ONLY the incompatible-tagged set (intersection) and does not subtract it.
        self.assertIn("^", q)
        self.assertIn(INCOMPATIBLE, q)
        self.assertNotIn(f"- (attr(tags, '\\b{INCOMPATIBLE}", q)

    def test_local_exec_without_negative_tags_has_no_trailing_subtraction(self):
        q = g._build_tag_query(["ci-default"], "//...", local_exec=True)
        self.assertNotIn(" - (", q)  # no negatives -> no subtraction clause

    def test_local_exec_keeps_other_negative_tags(self):
        q = g._build_tag_query(["ci-default", "-flaky"], "//...", local_exec=True)
        self.assertIn("^", q)
        self.assertIn("- (attr(tags, '\\bflaky", q)
        # The incompatible tag is required, not subtracted.
        self.assertNotIn(f"- (attr(tags, '\\b{INCOMPATIBLE}", q)

    def test_multiple_positive_tags_are_unioned(self):
        q = g._build_tag_query(["ci-default", "ci-all-variants"], "//...", local_exec=False)
        self.assertIn("ci-default", q)
        self.assertIn("ci-all-variants", q)
        self.assertIn(" + ", q)


class TestExpandEvergreenVariables(unittest.TestCase):
    def test_plain_variable(self):
        self.assertEqual(g.expand_evergreen_variables("${a}", {"a": "x"}), "x")

    def test_missing_variable_without_default_is_empty(self):
        self.assertEqual(g.expand_evergreen_variables("${a}", {}), "")

    def test_default_used_when_unset(self):
        self.assertEqual(g.expand_evergreen_variables("${a|d}", {}), "d")

    def test_default_used_when_empty(self):
        self.assertEqual(g.expand_evergreen_variables("${a|d}", {"a": ""}), "d")

    def test_value_overrides_default(self):
        self.assertEqual(g.expand_evergreen_variables("${a|d}", {"a": "x"}), "x")

    def test_tag_filter_suffix_default_vs_override(self):
        text = "--test_tag_filters=${resmoke_tests_tag_filter}${resmoke_bazel_test_incompatible_filter|,-incompatible_with_bazel_remote_test}"
        rbe = g.expand_evergreen_variables(text, {"resmoke_tests_tag_filter": "ci-default"})
        self.assertEqual(rbe, "--test_tag_filters=ci-default,-incompatible_with_bazel_remote_test")
        local = g.expand_evergreen_variables(
            text,
            {
                "resmoke_tests_tag_filter": "ci-default",
                "resmoke_bazel_test_incompatible_filter": ",incompatible_with_bazel_remote_test",
            },
        )
        self.assertEqual(local, "--test_tag_filters=ci-default,incompatible_with_bazel_remote_test")


class FakeOwnershipMixin:
    """Stubs out the ownership lookups, which otherwise shell out to `bazel run`."""

    def setUp(self):
        super().setUp()
        for name, value in (
            ("resolve_codeowners", FAKE_CODEOWNERS),
            ("resolve_assignment_tags", FAKE_ASSIGNMENT_TAGS),
        ):
            patcher = mock.patch.object(g, name, return_value=value)
            patcher.start()
            self.addCleanup(patcher.stop)


class TestMakeResultsTask(FakeOwnershipMixin, unittest.TestCase):
    @staticmethod
    def _exec_vars(task):
        for cmd in task["commands"]:
            if cmd.get("func") == "execute resmoke tests via bazel":
                return cmd.get("vars", {})
        return {}

    @staticmethod
    def _funcs(task):
        return [c.get("func") for c in task["commands"]]

    def test_rbe_result_task_fetches_remote_and_injects_nothing(self):
        task = g.make_results_task("//x:y", resmoke_disable_rbe=False)
        self.assertIn("fetch remote test results", self._funcs(task))
        self.assertNotIn("resmoke_disable_rbe", self._exec_vars(task))

    def test_local_result_task_gathers_local_and_self_marks(self):
        task = g.make_results_task("//x:y", resmoke_disable_rbe=True)
        self.assertIn("gather local test results", self._funcs(task))
        ev = self._exec_vars(task)
        self.assertEqual(ev["resmoke_disable_rbe"], "true")
        self.assertEqual(ev["resmoke_bazel_test_incompatible_filter"], g.LOCAL_INCOMPATIBLE_FILTER)
        self.assertEqual(g.LOCAL_INCOMPATIBLE_FILTER, ",incompatible_with_bazel_remote_test")


class TestMakeLocalResultsTask(FakeOwnershipMixin, unittest.TestCase):
    @staticmethod
    def _funcs(task):
        return [c.get("func") for c in task["commands"]]

    @staticmethod
    def _commands(task):
        return [c.get("func") or c.get("command") for c in task["commands"]]

    def setUp(self):
        super().setUp()
        self.task = g.make_local_results_task("//x:y")

    def test_named_after_target_and_tagged_local(self):
        self.assertEqual(self.task["name"], "//x:y")
        self.assertIn(g.LOCAL_TASK_TAG, self.task["tags"])
        self.assertEqual(g.LOCAL_TASK_TAG, "resmoke_local_test")

    def test_is_self_contained_setup_execute_gather(self):
        cmds = self._commands(self.task)
        # Sets up the workspace itself (not relying on a task group's setup_group).
        self.assertIn("git get project and add git tag", cmds)
        self.assertIn("set up venv", cmds)
        self.assertIn("s3.get", cmds)  # downloads the dist-test binaries
        # Then runs locally and gathers local results.
        self.assertIn("execute resmoke tests via bazel", cmds)
        self.assertIn("gather local test results", cmds)

    def test_execute_runs_locally_with_incompatible_filter(self):
        ev = next(
            c["vars"]
            for c in self.task["commands"]
            if c.get("func") == "execute resmoke tests via bazel"
        )
        self.assertEqual(ev["resmoke_disable_rbe"], "true")
        self.assertEqual(ev["result_task"], True)
        self.assertEqual(ev["resmoke_bazel_test_incompatible_filter"], g.LOCAL_INCOMPATIBLE_FILTER)
        self.assertEqual(ev["targets"], "//x:y")

    def test_no_remote_fetch(self):
        self.assertNotIn("fetch remote test results", self._funcs(self.task))

    def test_task_definition_carries_no_run_on(self):
        # run_on lives on the per-variant task ref, never on the shared standalone task definition.
        self.assertNotIn("run_on", self.task)


class _FakeVariant:
    def __init__(self, name, large_distro_name=None, xlarge_distro_name=None):
        self.name = name
        self._expansions = {
            "large_distro_name": large_distro_name,
            "xlarge_distro_name": xlarge_distro_name,
        }

    def expansion(self, key):
        return self._expansions.get(key)


class TestResolveLargeHostDistro(unittest.TestCase):
    def test_returns_none_when_not_tagged(self):
        variant = _FakeVariant("v", large_distro_name="big")
        tags = {"//local:small": ["other"]}
        self.assertIsNone(g.resolve_large_host_distro(variant, "//local:small", tags))

    def test_returns_variant_large_distro_when_tagged(self):
        variant = _FakeVariant("v", large_distro_name="big")
        tags = {"//local:big": [g.REQUIRES_LARGE_HOST_TAG]}
        self.assertEqual(g.resolve_large_host_distro(variant, "//local:big", tags), "big")

    def test_same_target_resolves_per_variant(self):
        # The same requires_large_host suite lands on each variant's own large distro.
        tags = {"//local:big": [g.REQUIRES_LARGE_HOST_TAG]}
        a = _FakeVariant("a", large_distro_name="distro-a")
        b = _FakeVariant("b", large_distro_name="distro-b")
        self.assertEqual(g.resolve_large_host_distro(a, "//local:big", tags), "distro-a")
        self.assertEqual(g.resolve_large_host_distro(b, "//local:big", tags), "distro-b")

    def test_raises_when_tagged_but_variant_lacks_large_distro(self):
        variant = _FakeVariant("v", large_distro_name=None)
        tags = {"//local:big": [g.REQUIRES_LARGE_HOST_TAG]}
        with self.assertRaisesRegex(RuntimeError, "large_distro_name"):
            g.resolve_large_host_distro(variant, "//local:big", tags)

    def test_returns_variant_xlarge_distro_when_tagged(self):
        variant = _FakeVariant("v", large_distro_name="big", xlarge_distro_name="huge")
        tags = {"//local:xl": [g.REQUIRES_XLARGE_HOST_TAG]}
        self.assertEqual(g.resolve_large_host_distro(variant, "//local:xl", tags), "huge")

    def test_xlarge_wins_over_large_when_both_tagged(self):
        variant = _FakeVariant("v", large_distro_name="big", xlarge_distro_name="huge")
        tags = {"//local:xl": [g.REQUIRES_LARGE_HOST_TAG, g.REQUIRES_XLARGE_HOST_TAG]}
        self.assertEqual(g.resolve_large_host_distro(variant, "//local:xl", tags), "huge")

    def test_raises_when_xlarge_tagged_but_variant_lacks_xlarge_distro(self):
        variant = _FakeVariant("v", large_distro_name="big")
        tags = {"//local:xl": [g.REQUIRES_XLARGE_HOST_TAG]}
        with self.assertRaisesRegex(RuntimeError, "xlarge_distro_name"):
            g.resolve_large_host_distro(variant, "//local:xl", tags)


class _FakeTask:
    raw = {"commands": []}


class TestVariantCqueryFlagsAutoReverter(unittest.TestCase):
    def test_auto_reverter_context_overrides_resmoke_test_targets(self):
        expansions = {
            "resmoke_test_targets": "//jstests/suites/replication:...",
            "auto_reverter_context": '{"failing_task": "//jstests/suites/query-execution:core"}',
        }
        _, _, pattern = g.variant_cquery_flags(_FakeVariant("v"), _FakeTask(), expansions)
        self.assertEqual(pattern, "//jstests/suites/query-execution:core")

    def test_resmoke_test_targets_used_without_auto_reverter_context(self):
        expansions = {"resmoke_test_targets": "//jstests/suites/replication:..."}
        _, _, pattern = g.variant_cquery_flags(_FakeVariant("v"), _FakeTask(), expansions)
        self.assertEqual(pattern, "//jstests/suites/replication:...")


class TestQueryTargetInfo(unittest.TestCase):
    def test_parses_streamed_jsonproto_attributes(self):
        lines = [
            json.dumps(
                {
                    "rule": {
                        "name": "//jstests/suites/replication:replica_sets",
                        "attribute": [
                            {"name": "shard_count", "intValue": 40},
                            {
                                "name": "tags",
                                "stringListValue": [
                                    "requires_large_host",
                                    "resources:memory:14336",
                                ],
                            },
                        ],
                    }
                }
            ),
            json.dumps(
                {
                    "rule": {
                        "name": "@@//x:y",
                        "attribute": [{"name": "shard_count", "intValue": -1}],
                    }
                }
            ),
        ]
        completed = mock.Mock(stdout="\n".join(lines) + "\n")
        with mock.patch.object(g.subprocess, "run", return_value=completed):
            info = g.query_target_info(["//jstests/suites/replication:replica_sets", "//x:y"])
        self.assertEqual(
            info["//jstests/suites/replication:replica_sets"],
            g.TargetInfo(["requires_large_host", "resources:memory:14336"], shard_count=40),
        )
        # @@ / @ repo prefixes are stripped so keys match the query target names.
        self.assertEqual(info["//x:y"], g.TargetInfo([], shard_count=1))

    def test_empty_targets_skips_bazel(self):
        with mock.patch.object(g.subprocess, "run") as run:
            self.assertEqual(g.query_target_info([]), {})
        run.assert_not_called()


class TestSplitAcrossHosts(FakeOwnershipMixin, unittest.TestCase):
    INFO = g.TargetInfo(["ci-all-variants", "split_across_3_hosts"], shard_count=40)

    def _exec_vars(self, task):
        return next(
            c["vars"]
            for c in task["commands"]
            if c.get("func") == "execute resmoke tests via bazel"
        )

    def test_one_task_per_host(self):
        tasks = g.make_local_results_tasks("//x:y", self.INFO)
        self.assertEqual(
            [task["name"] for task in tasks],
            ["//x:y_host_0_of_3", "//x:y_host_1_of_3", "//x:y_host_2_of_3"],
        )
        for index, task in enumerate(tasks):
            # The runner activates them by tag, like any other local task.
            self.assertIn(g.LOCAL_TASK_TAG, task["tags"])
            ev = self._exec_vars(task)
            self.assertEqual(ev["targets"], "//x:y")
            self.assertEqual(ev["resmoke_host_shard_index"], str(index))
            self.assertEqual(ev["resmoke_host_shard_count"], "3")
            self.assertEqual(ev["resmoke_shards_per_host"], "14")

    def test_untagged_suite_is_one_plain_task(self):
        (task,) = g.make_local_results_tasks("//x:y", g.TargetInfo(["other"], shard_count=40))
        self.assertEqual(task, g.make_local_results_task("//x:y"))
        self.assertNotIn("resmoke_host_shard_count", self._exec_vars(task))

    def test_auto_reverter_reruns_the_suite_of_a_host_task(self):
        context = json.dumps({"failing_task": "//x:y_host_2_of_3"})
        self.assertEqual(
            g.get_auto_reverter_failing_task({"auto_reverter_context": context}), "//x:y"
        )
        self.assertEqual(g.strip_host_shard_suffix("//x:multi_host_y"), "//x:multi_host_y")

    def test_generated_project(self):
        variant = _FakeVariant("v", xlarge_distro_name="huge")
        info = {
            "//x:y": g.TargetInfo([*self.INFO.tags, g.REQUIRES_XLARGE_HOST_TAG], 40),
            "//x:z": g.TargetInfo([]),
        }
        with (
            tempfile.TemporaryDirectory() as tmpdir,
            mock.patch.dict(g.os.environ, {"BUILD_WORKSPACE_DIRECTORY": "."}),
            mock.patch.object(g, "read_config_file", return_value={}),
            mock.patch.object(g, "parse_evergreen_file"),
            mock.patch.object(
                g, "select_resmoke_variant_tasks", return_value=[(variant, _FakeTask())]
            ),
            mock.patch.object(
                g,
                "query_targets",
                side_effect=lambda *_, resmoke_disable_rbe: sorted(info)
                if resmoke_disable_rbe
                else [],
            ),
            mock.patch.object(g, "query_target_info", return_value=info),
        ):
            outfile = os.path.join(tmpdir, "out.json")
            g.main(outfile)
            with open(outfile) as f:
                project = json.load(f)

        (build_variant,) = project["buildvariants"]
        hosts = [f"//x:y_host_{i}_of_3" for i in range(3)]
        self.assertEqual([ref["name"] for ref in build_variant["tasks"]], [*hosts, "//x:z"])
        self.assertEqual(
            [ref.get("run_on") for ref in build_variant["tasks"]], [["huge"]] * 3 + [None]
        )
        self.assertEqual(
            build_variant["display_tasks"], [{"name": "//x:y", "execution_tasks": hosts}]
        )
        self.assertEqual(sorted(t["name"] for t in project["tasks"]), sorted([*hosts, "//x:z"]))


if __name__ == "__main__":
    unittest.main()
