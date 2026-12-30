"""Unit tests for buildscripts/virtual_result_tasks.py."""

import dataclasses
import json
import os
import tempfile
import unittest
from unittest.mock import MagicMock, patch

import structlog

from buildscripts import virtual_result_tasks as vrt
from buildscripts.resmokelib.hang_analyzer import attach_core_analyzer_task


def setUpModule():
    """Render structlog tracebacks as plain text, for the cp1252 console of Windows test hosts."""
    structlog.configure(
        processors=[
            structlog.dev.ConsoleRenderer(
                colors=False, exception_formatter=structlog.dev.plain_traceback
            )
        ]
    )


def tearDownModule():
    structlog.reset_defaults()


def _write(path, content=""):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(content)


class _TmpDirTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name
        self.workdir = os.path.join(self.tmp, "mci")
        self.src = os.path.join(self.workdir, "src")
        os.makedirs(self.src)
        cwd = os.getcwd()
        os.chdir(self.src)
        self.addCleanup(os.chdir, cwd)
        self.bep = os.path.join(self.src, "build_events.json")
        _write(self.bep, json.dumps({"started": {"uuid": "inv-1"}}) + "\n")
        self.ctx = vrt.RunnerContext(
            workdir=self.workdir,
            project="proj",
            build_variant="bv",
            revision="rev",
            task_id="runner",
            execution=0,
            build_events_file=self.bep,
        )

    def _staged(self, **kwargs):
        defaults = dict(
            label="//jstests/suites:core",
            task_id="vtask",
            execution=0,
            workdir=os.path.join(self.tmp, "staged"),
            status="success",
            has_cores=False,
            report_file=None,
            engflow_invocation_id="inv-1",
        )
        return vrt.StagedTarget(**{**defaults, **kwargs})


class TestTargetStatus(_TmpDirTest):
    def test_fetch_failure(self):
        self.assertEqual(vrt.target_status(1, self.tmp), "failed")

    def test_test_failures_expansion(self):
        _write(os.path.join(self.tmp, "results", "test_failures_exist.yml"))
        self.assertEqual(vrt.target_status(0, self.tmp), "failed")

    def test_report_failures(self):
        _write(os.path.join(self.tmp, "report.json"), json.dumps({"results": [], "failures": 2}))
        self.assertEqual(vrt.target_status(0, self.tmp), "failed")

    def test_success(self):
        _write(os.path.join(self.tmp, "report.json"), json.dumps({"results": [], "failures": 0}))
        self.assertEqual(vrt.target_status(0, self.tmp), "success")

    def test_success_without_report(self):
        # e.g. the disabled RBE mirror variant, which skips fetching results.
        self.assertEqual(vrt.target_status(0, self.tmp), "success")


class TestFindCores(_TmpDirTest):
    def test_core_in_test_outputs(self):
        _write(os.path.join(self.tmp, "results", "a", "shard_0", "test.outputs", "dump.123.core"))
        self.assertTrue(vrt.find_cores(self.tmp))

    def test_no_cores(self):
        _write(os.path.join(self.tmp, "results", "a", "shard_0", "test.outputs", "log.txt"))
        _write(os.path.join(self.tmp, "results", "a", "elsewhere.core"))
        self.assertFalse(vrt.find_cores(self.tmp))


class TestCollectArtifactUploads(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.staged = self._staged()
        shard = os.path.join(self.staged.workdir, "results", "jstests", "suites", "core", "shard_0")
        for name in [
            "shard_0_test.outputs__outputs.zip",
            "shard_0_test.outputs_manifest__MANIFEST",
            "shard_0_test.log",
            "unrelated.json",
        ]:
            _write(os.path.join(shard, name))
        _write(os.path.join(self.staged.workdir, "bazel-invocation.txt"))
        _write(os.path.join(self.staged.workdir, vrt.TRUNK_UPLOAD_LOG))
        self.uploads = vrt.collect_artifact_uploads(self.ctx, self.staged)
        self.artifacts = {upload[4]["name"]: upload for upload in self.uploads}

    def test_matches_result_task_s3_put_names_and_keys(self):
        _, key, content_type, public, artifact = self.artifacts["shard_0_test.outputs__outputs.zip"]
        self.assertEqual(
            key,
            "proj/bv/rev/vtask/jstests/suites/core/shard_0/shard_0_test.outputs__outputs.zip",
        )
        self.assertEqual(content_type, "application/zip")
        self.assertFalse(public)
        self.assertEqual(artifact["url"], f"https://mciuploads.s3.amazonaws.com/{key}")
        self.assertEqual(artifact["bucket"], "mciuploads")
        self.assertEqual(artifact["file_key"], key)
        # The project variables the result task's s3.put signs with, for Evergreen to presign.
        self.assertEqual(artifact["aws_key_var_name"], "aws_key_new")
        self.assertEqual(artifact["aws_secret_var_name"], "aws_secret")
        self.assertNotIn("unrelated.json", self.artifacts)

    def test_core_analyzer_can_pair_outputs_with_manifests(self):
        """Mirrors the artifact matching of extractor.download_bazel_result_task_cores."""
        names = list(self.artifacts)
        outputs = [n for n in names if "test.outputs" in n and n.endswith(".zip")]
        manifests = [n for n in names if "_manifest__MANIFEST" in n]
        self.assertEqual(
            [m.replace("_manifest__MANIFEST", "__outputs.zip") for m in manifests], outputs
        )

    def test_bazel_invocation_is_public(self):
        _, key, _, public, artifact = self.artifacts["Bazel invocation for local usage"]
        self.assertEqual(key, "proj/bv/rev/bazel-invocation-vtask.txt")
        self.assertTrue(public)
        self.assertEqual(artifact["visibility"], "public")

    def test_trunk_upload_log_is_private(self):
        _, key, content_type, public, _ = self.artifacts["Trunk upload log"]
        self.assertEqual(key, f"proj/bv/rev/vtask/{vrt.TRUNK_UPLOAD_LOG}")
        self.assertEqual(content_type, "text/plain")
        self.assertFalse(public)


class TestEngflowLinkArtifacts(_TmpDirTest):
    def _links(self, *entries):
        _write(os.path.join(self.tmp, "src", "engflow_links.json"), json.dumps(list(entries)))
        return vrt.engflow_link_artifacts(self.tmp)

    def test_unencodable_link_falls_back_to_invocation(self):
        """Evergreen URL-escapes pushed artifact links, which breaks the query and fragment."""
        entry = {
            "name": "EngFlow remote execution details - this target",
            "link": "https://x/invocations/default/inv?treeFilterStatus=failed#targets-abc==",
            "visibility": "public",
            "ignore_for_fetch": True,
            "do_not_encode_link": True,
        }
        self.assertEqual(
            self._links(entry),
            [
                {
                    "name": vrt.ENGFLOW_INVOCATION_LINK_NAME,
                    "url": "https://x/invocations/default/inv",
                    "visibility": "public",
                }
            ],
        )

    def test_plain_link_is_kept(self):
        entry = {"name": "EngFlow", "link": "https://x/invocations/default/inv"}
        self.assertEqual(
            self._links(entry),
            [
                {
                    "name": "EngFlow",
                    "url": "https://x/invocations/default/inv",
                    "visibility": "public",
                }
            ],
        )

    def test_missing_file(self):
        self.assertEqual(vrt.engflow_link_artifacts(self.tmp), [])


class TestStageTarget(_TmpDirTest):
    def setUp(self):
        super().setUp()
        _write(os.path.join(self.src, "bazel-invocation.txt"), "bazel test //x:y\n")
        self.s3 = MagicMock()
        patcher = patch("buildscripts.virtual_result_tasks.subprocess.run", side_effect=self._fetch)
        self.run = patcher.start()
        self.addCleanup(patcher.stop)
        self.fail_tests = False
        self.report_results = [{"test_file": "a.js", "status": "pass"}]
        self.processed = []
        processors = patch.object(vrt, "RESULT_PROCESSORS", (self._process,))
        processors.start()
        self.addCleanup(processors.stop)
        self.processor_status = None

    def _process(self, ctx, staged):
        """Stand in for the result processors, e.g. the Trunk upload."""
        self.processed.append((staged.label, staged.execution, staged.status))
        if self.processor_status:
            staged.status = self.processor_status

    def _fetch(self, args, cwd, env, stdout, stderr):
        """Stand in for fetch_remote_test_results.sh."""
        workdir = env["workdir"]
        shard = os.path.join(workdir, "results", "suites", "core", "shard_0")
        _write(os.path.join(shard, "shard_0_test.log"), "log")
        _write(
            os.path.join(workdir, "report.json"),
            json.dumps({"results": self.report_results, "failures": 1 if self.fail_tests else 0}),
        )
        return MagicMock(returncode=0)

    def test_stages_and_uploads(self):
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)

        env = self.run.call_args.kwargs["env"]
        self.assertEqual(env["test_label"], "//suites:core")
        self.assertEqual(env["BEP_FILE"], self.bep)
        self.assertEqual(env["workdir"], staged.workdir)
        self.assertTrue(
            staged.workdir.startswith(os.path.join(self.workdir, "virtual_result_tasks"))
        )
        with open(os.path.join(staged.workdir, "resmoke-tests-bazel-invocation.txt")) as f:
            self.assertEqual(f.read(), "bazel test //x:y\n")

        self.assertEqual(staged.status, "success")
        self.assertEqual(staged.report_file, os.path.join(staged.workdir, "report.json"))
        self.assertEqual(staged.engflow_invocation_id, "inv-1")
        self.assertEqual(staged.engflow_cost, {})
        uploaded_keys = sorted(c.args[2] for c in self.s3.upload_file.call_args_list)
        self.assertEqual(
            uploaded_keys,
            [
                "proj/bv/rev/vtask/fetch_remote_test_results.log",
                "proj/bv/rev/vtask/suites/core/shard_0/shard_0_test.log",
            ],
        )
        self.assertEqual(
            sorted(a["name"] for a in staged.artifacts), ["Result fetch log", "shard_0_test.log"]
        )

    def test_report_without_results_is_not_uploaded(self):
        """Evergreen rejects test results files without any results."""
        self.report_results = []
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(staged.status, "success")
        self.assertIsNone(staged.report_file)
        self.assertNotIn("test_results", vrt.command_completion(staged))

    def test_failed_target_links_runner_binaries(self):
        self.fail_tests = True
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(staged.status, "failed")
        self.assertIn(
            "proj/bv/rev/tests/mongo-tests-runner-0.tgz", [a["url"] for a in staged.artifacts][-1]
        )

    def test_reuses_staging_for_the_same_execution(self):
        first = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        second = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(first, second)
        self.assertEqual(self.run.call_count, 1)

    def test_prices_the_remote_execution_of_the_target(self):
        events = [
            {"started": {"uuid": "inv-1"}},
            {
                "id": {"configuration": {"id": "arm"}},
                "configuration": {"cpu": "aarch64"},
            },
            {
                "id": {"targetConfigured": {"label": "//suites:core"}},
                "configured": {"testSize": "LARGE"},
            },
            {
                "id": {"testResult": {"label": "//suites:core", "configuration": {"id": "arm"}}},
                "testResult": {
                    "executionInfo": {
                        "strategy": "remote",
                        "timingBreakdown": {
                            "child": [
                                {"name": "setupTime", "time": "600s"},
                                {"name": "executionWallTime", "time": "3000s"},
                            ]
                        },
                    }
                },
            },
        ]
        _write(self.bep, "".join(json.dumps(event) + "\n" for event in events))

        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)

        # One worker-hour in the 2 vCPU pool.
        self.assertEqual(
            staged.engflow_cost,
            {"estimated_cost_usd": 0.028, "worker_hours": 1.0, "rate_usd_per_worker_hour": 0.028},
        )
        self.assertEqual(
            vrt.command_completion(staged)["external_metadata"],
            {
                "engflow_invocation_id": "inv-1",
                "estimated_cost_usd": 0.028,
                "worker_hours": 1.0,
                "rate_usd_per_worker_hour": 0.028,
            },
        )
        # The estimate survives the staging being reused, e.g. for a target held back with cores.
        self.assertEqual(
            vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3).engflow_cost,
            staged.engflow_cost,
        )

    def test_failing_to_price_the_target_does_not_fail_its_staging(self):
        with patch.object(vrt, "target_cost_from_bep", side_effect=ValueError("bad BEP")):
            staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)

        self.assertEqual(staged.status, "success")
        self.assertEqual(staged.engflow_cost, {})

    def test_restages_for_a_new_execution(self):
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 1, self.s3)
        self.assertEqual(staged.execution, 1)
        self.assertEqual(self.run.call_count, 2)

    def test_processes_results_with_the_fetched_status(self):
        self.fail_tests = True
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(self.processed, [("//suites:core", 0, "failed")])

    def test_status_set_by_processing_decides_the_completion(self):
        self.fail_tests = True
        self.processor_status = "success"
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(staged.status, "success")
        self.assertNotIn(
            "Test binaries and libraries (resmoke_tests)", [a["name"] for a in staged.artifacts]
        )
        self.assertEqual(vrt.command_completion(staged)["status"], "success")

    def test_processes_once_per_execution(self):
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 1, self.s3)
        self.assertEqual([execution for _, execution, _ in self.processed], [0, 1])


class TestProcessResults(_TmpDirTest):
    def test_runs_processors_in_order(self):
        calls = []

        def first(ctx, staged):
            calls.append("first")
            staged.status = "success"

        def second(ctx, staged):
            calls.append(("second", staged.status))

        staged = self._staged(status="failed")
        with patch.object(vrt, "RESULT_PROCESSORS", (first, second)):
            vrt.process_results(self.ctx, staged)
        self.assertEqual(calls, ["first", ("second", "success")])
        self.assertEqual(staged.status, "success")

    def test_failing_processor_does_not_stop_the_rest(self):
        calls = []

        def broken(ctx, staged):
            raise RuntimeError("boom")

        def after(ctx, staged):
            calls.append("after")

        with patch.object(vrt, "RESULT_PROCESSORS", (broken, after)):
            vrt.process_results(self.ctx, self._staged())
        self.assertEqual(calls, ["after"])


class TestUploadToTrunk(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.staged = self._staged(report_file=os.path.join(self.tmp, "staged", "report.json"))
        os.makedirs(self.staged.workdir)
        environ = {
            "TRUNK_API_V2_TOKEN": "token",
            "TRUNK_ORG_URL_SLUG": "mongodb",
            "TRUNK_DISPLAY_TASK_NAME": "runner_display",
            "TRUNK_TASK_NAME": "resmoke_tests",
            "TRUNK_JUNIT_PATHS": "runner.xml",
        }
        patcher = patch.dict(os.environ, environ)
        patcher.start()
        self.addCleanup(patcher.stop)
        patcher = patch(
            "buildscripts.virtual_result_tasks.subprocess.run",
            return_value=MagicMock(returncode=0),
        )
        self.run = patcher.start()
        self.addCleanup(patcher.stop)

    def test_uploads_the_report_as_the_virtual_task(self):
        vrt.upload_to_trunk(self.ctx, self.staged)

        (args,), kwargs = self.run.call_args
        self.assertEqual(args, ["bash", os.path.abspath(vrt.TRUNK_UPLOAD_SCRIPT)])
        env = kwargs["env"]
        self.assertEqual(env["TRUNK_REPORT_FILE"], self.staged.report_file)
        # The suite of the Trunk test id, as a host run of the result task would report it.
        self.assertEqual(env["TRUNK_TASK_NAME"], "//jstests/suites:core")
        self.assertNotIn("TRUNK_DISPLAY_TASK_NAME", env)
        self.assertNotIn("TRUNK_JUNIT_PATHS", env)
        self.assertEqual(env["workdir"], self.staged.workdir)
        self.assertEqual(env["TRUNK_CLI_DIR"], os.path.join(self.ctx.staging_root, "trunk-cli"))
        # Inherited from the runner, which gets them from the "trunk_upload_env" expansions.
        self.assertEqual(env["TRUNK_API_V2_TOKEN"], "token")
        self.assertEqual(env["TRUNK_ORG_URL_SLUG"], "mongodb")

    def test_uses_the_tasks_trunk_cli_dir(self):
        with patch.dict(os.environ, {"TRUNK_CLI_DIR": "/task/trunk-cli"}):
            vrt.upload_to_trunk(self.ctx, self.staged)
        self.assertEqual(self.run.call_args.kwargs["env"]["TRUNK_CLI_DIR"], "/task/trunk-cli")

    def test_logs_to_the_staging(self):
        vrt.upload_to_trunk(self.ctx, self.staged)
        stdout = self.run.call_args.kwargs["stdout"]
        self.assertEqual(stdout.name, os.path.join(self.staged.workdir, vrt.TRUNK_UPLOAD_LOG))
        self.assertTrue(os.path.exists(stdout.name))

    def test_skips_a_target_without_results(self):
        vrt.upload_to_trunk(self.ctx, self._staged(report_file=None))
        self.run.assert_not_called()


def _test_result_event(label, *sizes):
    outputs = [
        {"name": f"out{i}", "uri": f"bytestream://cas/blobs/hash{i}/{size}"}
        for i, size in enumerate(sizes)
    ]
    return json.dumps(
        {"id": {"testResult": {"label": label}}, "testResult": {"testActionOutput": outputs}}
    )


class TestStagingSpace(unittest.TestCase):
    def _space(self, mem=100, free=100, reserve=10):
        return vrt.StagingSpace(
            "/shm", reserve_bytes=reserve, mem_available=lambda: mem, free_bytes=lambda _: free
        )

    def test_claims_what_fits_in_memory_left(self):
        space = self._space(mem=100, reserve=10)
        self.assertEqual(space.claim("a", 90), os.path.join("/shm", vrt.STAGING_DIRNAME, "a"))
        self.assertIsNone(self._space(mem=100, reserve=10).claim("a", 91))

    def test_bound_by_free_space(self):
        self.assertIsNone(self._space(mem=1000, free=50).claim("a", 51))

    def test_targets_being_fetched_count_until_settled(self):
        space = self._space(mem=100, reserve=0)
        self.assertIsNotNone(space.claim("a", 60))
        self.assertIsNone(space.claim("b", 60))
        space.release("a")
        self.assertIsNotNone(space.claim("b", 60))


class TestOutputsBytes(_TmpDirTest):
    def test_sums_the_targets_outputs(self):
        with open(self.bep, "a") as f:
            f.write(_test_result_event("//suites:core", 10, 5) + "\n")
            f.write(_test_result_event("//suites:core", 7) + "\n")
            f.write(_test_result_event("//suites:core_other", 100) + "\n")
        self.assertEqual(vrt.outputs_bytes(self.bep, "//suites:core"), 22)

    def test_unknown_size(self):
        with open(self.bep, "a") as f:
            f.write(_test_result_event("//suites:core", "nosize") + "\n")
        self.assertIsNone(vrt.outputs_bytes(self.bep, "//suites:core"))

    def test_no_outputs(self):
        self.assertIsNone(vrt.outputs_bytes(self.bep, "//suites:core"))


class TestStageTargetInMemory(TestStageTarget):
    def setUp(self):
        super().setUp()
        self.shm = os.path.join(self.tmp, "shm")
        os.makedirs(self.shm)
        self.mem = 1000
        self.out_of_space = 0
        space = vrt.StagingSpace(
            self.shm, reserve_bytes=0, mem_available=lambda: self.mem, free_bytes=lambda _: 1000
        )
        self.ctx = dataclasses.replace(self.ctx, staging_space=space)
        with open(self.bep, "a") as f:
            f.write(_test_result_event("//suites:core", 10) + "\n")

    def _fetch(self, args, cwd, env, stdout, stderr):
        if self.out_of_space:
            self.out_of_space -= 1
            stdout.write("unzip: write error (disk full?)\n")
            return MagicMock(returncode=1)
        return super()._fetch(args, cwd, env, stdout, stderr)

    def test_stages_and_uploads(self):
        """Overrides the on-disk test: a target that fits is staged in memory, linked from disk."""
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        link = vrt.staging_dir(self.ctx, "//suites:core")
        self.assertEqual(
            staged.workdir, os.path.join(self.shm, "virtual_result_tasks", "suites_core")
        )
        self.assertEqual(os.path.realpath(link), os.path.realpath(staged.workdir))
        self.assertEqual(self.run.call_args.kwargs["env"]["workdir"], staged.workdir)
        self.assertEqual(staged.status, "success")
        self.assertEqual(staged.report_file, os.path.join(staged.workdir, "report.json"))

        vrt.cleanup(self.ctx, staged)
        self.assertFalse(os.path.lexists(link))
        self.assertFalse(os.path.exists(staged.workdir))

    def test_target_that_may_not_fit_is_staged_on_disk(self):
        self.mem = 10 * vrt.MAX_OUTPUTS_COMPRESSION_RATIO - 1
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(staged.workdir, vrt.staging_dir(self.ctx, "//suites:core"))
        self.assertFalse(os.path.islink(staged.workdir))

    def test_restages_on_disk_when_memory_runs_out(self):
        self.out_of_space = 1
        staged = vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(self.run.call_count, 2)
        self.assertEqual(staged.workdir, vrt.staging_dir(self.ctx, "//suites:core"))
        self.assertFalse(os.path.islink(staged.workdir))
        self.assertEqual(staged.status, "success")
        self.assertEqual(os.listdir(os.path.join(self.shm, "virtual_result_tasks")), [])

    def test_memory_is_released_after_fetching(self):
        vrt.stage_target(self.ctx, "//suites:core", "vtask", 0, self.s3)
        self.assertEqual(self.ctx.staging_space._fetching, {})


class TestPushCompletion(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.evg_api = MagicMock()
        self.evg_api._create_url.side_effect = lambda endpoint: f"https://evg/rest/v2{endpoint}"
        self.evg_api._call_api.return_value.json.return_value = {
            "results": [{"task_id": "vtask", "outcome": "success"}]
        }
        patcher = patch("buildscripts.virtual_result_tasks.requests.post")
        self.post = patcher.start()
        self.addCleanup(patcher.stop)
        self.stats = {"stats": {"total_count": 3, "failed_count": 1}, "created_at": "t"}
        self.post.return_value.json.return_value = {
            "results": [{"task_id": "vtask", "test_results": self.stats}]
        }

        self.test_results = {
            "files": [{"type": "native", "files": ["/r/report.json"]}],
            # The folder the log_info paths in the report are relative to.
            "log_dir": os.path.join(self.tmp, "staged", "build", "TestLogs"),
        }

    def _push_body(self):
        (call,) = self.evg_api._call_api.call_args_list
        self.assertEqual(call.args[0], "https://evg/rest/v2/task/runner/virtual_tasks/complete")
        self.assertEqual(call.kwargs["method"], "POST")
        return json.loads(call.kwargs["data"])

    def test_pushes_the_estimated_cost_of_the_target(self):
        cost = {"estimated_cost_usd": 0.38, "worker_hours": 2.4, "rate_usd_per_worker_hour": 0.157}

        vrt.push_completion(self.evg_api, self.ctx, self._staged(engflow_cost=cost))

        (completion,) = self._push_body()["tasks"]
        self.assertEqual(
            completion["external_metadata"], {"engflow_invocation_id": "inv-1", **cost}
        )

    def test_uploads_test_results_then_pushes(self):
        staged = self._staged(
            report_file="/r/report.json",
            status="failed",
            artifacts=[{"n": 1}],
        )
        vrt.push_completion(self.evg_api, self.ctx, staged)

        upload = self.post.call_args
        self.assertEqual(upload.args[0], "http://localhost:2285/virtual_tasks/test_results")
        self.assertEqual(
            upload.kwargs["json"]["tasks"][0]["test_results"],
            self.test_results,
        )
        self.assertEqual(
            self._push_body(),
            {
                "tasks": [
                    {
                        "task_id": "vtask",
                        "execution": 0,
                        "status": "failed",
                        "artifacts": [{"n": 1}],
                        "external_metadata": {"engflow_invocation_id": "inv-1"},
                        "test_results": self.stats,
                    }
                ]
            },
        )

    def test_without_report_skips_test_results(self):
        vrt.push_completion(self.evg_api, self.ctx, self._staged())
        self.post.assert_not_called()
        self.assertNotIn("test_results", self._push_body()["tasks"][0])

    def test_test_result_upload_error_raises(self):
        self.post.return_value.json.return_value = {
            "results": [{"task_id": "vtask", "error": "bad report"}]
        }
        with self.assertRaisesRegex(RuntimeError, "bad report"):
            vrt.push_completion(
                self.evg_api,
                self.ctx,
                self._staged(report_file="/r/report.json"),
            )
        self.evg_api._call_api.assert_not_called()

    def test_failed_outcome_raises(self):
        self.evg_api._call_api.return_value.json.return_value = {
            "results": [{"task_id": "vtask", "outcome": "failed", "reason": "not virtual"}]
        }
        with self.assertRaisesRegex(RuntimeError, "not virtual"):
            vrt.push_completion(self.evg_api, self.ctx, self._staged())

    def test_noop_outcome_is_not_an_error(self):
        self.evg_api._call_api.return_value.json.return_value = {
            "results": [{"task_id": "vtask", "outcome": "success", "reason": "already running"}]
        }
        vrt.push_completion(self.evg_api, self.ctx, self._staged())


class TestTargetExecution(unittest.TestCase):
    @staticmethod
    def _task(status, execution):
        return MagicMock(status=status, execution=execution, task_id="vtask")

    def test_finished_task_is_pushed_to_the_next_execution(self):
        self.assertEqual(vrt.target_execution(self._task("success", 0)), 1)
        self.assertEqual(vrt.target_execution(self._task("failed", 2)), 3)

    def test_unfinished_task_is_pushed_as_is(self):
        self.assertEqual(vrt.target_execution(self._task("undispatched", 2)), 2)


class TestRestart(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.evg_api = MagicMock()
        self.evg_api.task_by_id.return_value.execution = 0
        self.evg_api.task_by_id.return_value.priority = 5
        self.calls = []
        self.evg_api.configure_task.side_effect = lambda task_id, priority: self.calls.append(
            ("priority", task_id, priority)
        )
        self.evg_api.restart_task.side_effect = lambda task_id: self.calls.append(
            ("restart", task_id)
        )

    def _recorded(self):
        with open(vrt.DISABLED_TASKS_FILE) as f:
            return [json.loads(line) for line in f]

    def test_restarts_a_task_not_yet_at_the_execution(self):
        vrt.restart_if_needed(self.evg_api, "vtask", 1)
        self.evg_api.restart_task.assert_called_once_with("vtask")

    def test_disables_the_task_before_restarting_it(self):
        """A restarted task is activated, so it would otherwise be dispatched to a host."""
        vrt.restart_if_needed(self.evg_api, "vtask", 1)
        self.assertEqual(self.calls, [("priority", "vtask", -1), ("restart", "vtask")])
        self.assertEqual(self._recorded(), [{"task_id": "vtask", "priority": 5}])

    def test_re_enables_the_task_if_the_restart_fails(self):
        """Nothing pushes to a task that was not restarted, so it must not stay disabled."""
        self.evg_api.restart_task.side_effect = RuntimeError("evergreen down")
        with self.assertRaises(RuntimeError):
            vrt.restart_if_needed(self.evg_api, "vtask", 1)
        self.assertEqual(self.calls, [("priority", "vtask", -1), ("priority", "vtask", 5)])

    def test_does_not_restart_again_after_a_failed_push(self):
        """A retry of a push must not discard the execution the first attempt restarted."""
        self.evg_api.task_by_id.return_value.execution = 1
        vrt.restart_if_needed(self.evg_api, "vtask", 1)
        self.assertEqual(self.calls, [])
        self.assertFalse(os.path.exists(vrt.DISABLED_TASKS_FILE))

    def test_completions_restart_independently(self):
        self.evg_api.task_by_id.return_value.execution = 0
        self.evg_api.restart_task.side_effect = [RuntimeError("evergreen down"), None]
        vrt.restart_for_completions(
            self.evg_api,
            [{"task_id": "a", "execution": 1}, {"task_id": "b", "execution": 1}],
        )
        self.assertEqual([c.args[0] for c in self.evg_api.restart_task.call_args_list], ["a", "b"])


class TestRestorePriorities(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.evg_api = MagicMock()

    @staticmethod
    def _record(*entries):
        with open(vrt.DISABLED_TASKS_FILE, "a") as f:
            for task_id, priority in entries:
                f.write(json.dumps({"task_id": task_id, "priority": priority}) + "\n")

    def _restored(self):
        return [
            (c.args[0], c.kwargs["priority"]) for c in self.evg_api.configure_task.call_args_list
        ]

    def test_restores_each_disabled_task(self):
        self._record(("a", 5), ("b", 0))
        vrt.restore_priorities(self.evg_api)
        self.assertEqual(self._restored(), [("a", 5), ("b", 0)])

    def test_restores_the_priority_from_before_the_first_disable(self):
        """A task recorded twice was already disabled the second time."""
        self._record(("a", 5), ("a", -1))
        vrt.restore_priorities(self.evg_api)
        self.assertEqual(self._restored(), [("a", 5)])

    def test_restores_independently(self):
        self._record(("a", 5), ("b", 7))
        self.evg_api.configure_task.side_effect = [RuntimeError("evergreen down"), None]
        vrt.restore_priorities(self.evg_api)
        self.assertEqual(self._restored(), [("a", 5), ("b", 7)])

    def test_nothing_to_restore(self):
        vrt.restore_priorities(self.evg_api)
        self.evg_api.configure_task.assert_not_called()


class TestCompleteTarget(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.evg_api = MagicMock()
        self.evg_api.task_by_id.return_value.execution = 0
        self.evg_api.task_by_id.return_value.priority = 0
        self.task = MagicMock(display_name="//a:a", task_id="vtask")
        self.order = []
        self.evg_api.restart_task.side_effect = lambda task_id: self.order.append("restart")
        for name, effect in [
            ("push_completion", lambda *args: self.order.append("push")),
            ("cleanup", None),
        ]:
            patcher = patch(f"buildscripts.virtual_result_tasks.{name}", side_effect=effect)
            patcher.start()
            self.addCleanup(patcher.stop)

    def _complete(self, staged):
        with patch("buildscripts.virtual_result_tasks.stage_target", return_value=staged):
            return vrt.complete_target(self.evg_api, self.ctx, self.task, 1, MagicMock())

    def test_restarts_right_before_the_push(self):
        self.assertTrue(self._complete(self._staged(execution=1)))
        self.assertEqual(self.order, ["restart", "push"])

    def test_held_target_is_not_restarted(self):
        """A target held for core analysis would be dispatched to a host long before its push."""
        self.assertFalse(self._complete(self._staged(execution=1, has_cores=True)))
        self.assertEqual(self.order, [])


class TestCommandCompletion(_TmpDirTest):
    def test_file_schema(self):
        staged = self._staged(report_file="/r/report.json", artifacts=[{"name": "a"}])
        completion = vrt.command_completion(staged, [{"name": "b"}])
        self.assertEqual(completion["task_id"], "vtask")
        self.assertEqual(completion["status"], "success")
        self.assertEqual(completion["artifacts"], [{"name": "a"}, {"name": "b"}])
        self.assertEqual(
            completion["test_results"]["files"],
            [{"type": "native", "files": ["/r/report.json"]}],
        )
        self.assertEqual(
            completion["test_results"]["log_dir"],
            os.path.join(staged.workdir, "build", "TestLogs"),
        )
        self.assertIn("created_at", completion["test_results"])


class TestFinalize(_TmpDirTest):
    def test_splits_held_targets(self):
        tasks = []
        for name in ("//a:a", "//b:b"):
            task = MagicMock(display_name=name, task_id=f"id-{name}", status="undispatched")
            task.execution = 0
            tasks.append(task)

        def stage(ctx, label, task_id, execution, s3):
            return self._staged(
                label=label, task_id=task_id, workdir=self.tmp, has_cores=label == "//b:b"
            )

        analysis = {"tasks": [{"name": "core_analysis_x"}], "buildvariants": [{"name": "bv"}]}
        with (
            patch("buildscripts.virtual_result_tasks.stage_target", side_effect=stage),
            patch(
                "buildscripts.virtual_result_tasks.generate_core_analysis_tasks",
                return_value=analysis,
            ) as generate,
        ):
            vrt.finalize(MagicMock(), self.ctx, tasks, s3=MagicMock())

        with open(vrt.COMPLETIONS_FILE) as f:
            self.assertEqual([c["task_id"] for c in json.load(f)], ["id-//a:a"])
        with open(vrt.CORE_COMPLETIONS_FILE) as f:
            # Valid completions on their own, if linking their core analysis fails.
            self.assertEqual([c["task_id"] for c in json.load(f)], ["id-//b:b"])
        with open(vrt.HELD_TARGETS_FILE) as f:
            self.assertEqual([c["label"] for c in json.load(f)], ["//b:b"])
        with open(vrt.HANG_ANALYZER_TASKS_FILE) as f:
            self.assertEqual(json.load(f), analysis)
        self.assertEqual([s.label for s in generate.call_args.args[1]], ["//b:b"])

    def test_returns_tasks_that_fail_to_stage(self):
        tasks = [
            MagicMock(display_name=name, task_id=f"id-{name}", status="undispatched", execution=0)
            for name in ("//a:a", "//b:b")
        ]

        def stage(ctx, label, task_id, execution, s3):
            if label == "//a:a":
                raise RuntimeError("EngFlow unreachable")
            return self._staged(label=label, task_id=task_id, workdir=self.tmp)

        with (
            patch("buildscripts.virtual_result_tasks.stage_target", side_effect=stage),
            patch(
                "buildscripts.virtual_result_tasks.generate_core_analysis_tasks",
                return_value={"tasks": [], "buildvariants": []},
            ),
        ):
            failed = vrt.finalize(MagicMock(), self.ctx, tasks, s3=MagicMock())

        self.assertEqual([task.display_name for task in failed], ["//a:a"])
        with open(vrt.COMPLETIONS_FILE) as f:
            self.assertEqual([c["task_id"] for c in json.load(f)], ["id-//b:b"])

    def test_no_hang_analyzer_file_without_cores(self):
        with patch(
            "buildscripts.virtual_result_tasks.generate_core_analysis_tasks",
            return_value={"tasks": [], "buildvariants": []},
        ):
            vrt.finalize(MagicMock(), self.ctx, [], s3=MagicMock())
        self.assertFalse(os.path.exists(vrt.HANG_ANALYZER_TASKS_FILE))
        with open(vrt.COMPLETIONS_FILE) as f:
            self.assertEqual(json.load(f), [])


class TestAttachCoreAnalysis(_TmpDirTest):
    def setUp(self):
        super().setUp()
        self.staged = self._staged(has_cores=True, status="failed", workdir=self.tmp)
        with open(vrt.HELD_TARGETS_FILE, "w") as f:
            json.dump([vars(self.staged)], f)
        self.s3 = MagicMock()

    def _completions(self):
        with open(vrt.CORE_COMPLETIONS_FILE) as f:
            return json.load(f)

    def test_links_generated_task(self):
        analysis_task = MagicMock(task_id="core_analysis_id")
        with patch.object(
            attach_core_analyzer_task,
            "find_generated_core_analysis_task",
            return_value=(analysis_task, "0"),
        ):
            vrt.attach_core_analysis(MagicMock(), self.ctx, s3=self.s3)

        (completion,) = self._completions()
        self.assertEqual(completion["task_id"], "vtask")
        self.assertEqual(
            {a["name"]: a["url"] for a in completion["artifacts"]},
            {
                "Core Analyzer Task": "https://spruce.mongodb.com/task/core_analysis_id",
                "Core Analyzer Results": (
                    "https://mciuploads.s3.amazonaws.com/proj/bv/vtask/0/core-analyzer-results.tgz"
                ),
            },
        )
        self.assertEqual(
            self.s3.put_object.call_args.kwargs["Key"], "proj/bv/vtask/0/core-analyzer-results.tgz"
        )

    def test_still_completes_when_lookup_fails(self):
        with patch.object(
            attach_core_analyzer_task,
            "find_generated_core_analysis_task",
            side_effect=RuntimeError("evergreen down"),
        ):
            vrt.attach_core_analysis(MagicMock(), self.ctx, s3=self.s3)

        (completion,) = self._completions()
        self.assertEqual(completion["task_id"], "vtask")
        self.assertEqual(completion["artifacts"], [])

    def test_nothing_held(self):
        os.remove(vrt.HELD_TARGETS_FILE)
        vrt.attach_core_analysis(MagicMock(), self.ctx, s3=self.s3)
        self.assertFalse(os.path.exists(vrt.CORE_COMPLETIONS_FILE))


if __name__ == "__main__":
    unittest.main()
