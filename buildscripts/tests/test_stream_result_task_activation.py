"""Unit tests for buildscripts/stream_result_task_activation.py."""

import json
import os
import tempfile
import threading
import time
import unittest
from unittest.mock import MagicMock, patch

import structlog

from buildscripts.evergreen_activate_result_tasks import (
    activate_result_task_group,
    get_streamed_labels,
)
from buildscripts.stream_result_task_activation import (
    ActivationRouter,
    BEPTail,
    is_filtered_event,
    make_completer,
    parse_test_summary_label,
    watch,
)


def setUpModule():
    """Render structlog tracebacks as plain text.

    Several tests exercise the retry paths, which log the tolerated exception with exc_info.
    Unconfigured, structlog formats those with rich, whose box-drawing characters raise
    UnicodeEncodeError on the cp1252 console of the Windows test hosts.
    """
    structlog.configure(
        processors=[
            structlog.dev.ConsoleRenderer(
                colors=False, exception_formatter=structlog.dev.plain_traceback
            )
        ]
    )


def tearDownModule():
    structlog.reset_defaults()


def test_result_line(label, shard=0):
    return json.dumps(
        {
            "id": {"testResult": {"label": label, "run": 1, "shard": shard, "attempt": 1}},
            "testResult": {"status": "PASSED", "testActionOutput": []},
        }
    )


def test_summary_line(label):
    return json.dumps(
        {
            "id": {"testSummary": {"label": label}},
            "testSummary": {"overallStatus": "PASSED"},
        }
    )


def started_line(uuid="10929faf-4aed-48ba-83bd-58d136dcf79c"):
    return json.dumps({"id": {"started": {}}, "started": {"uuid": uuid}})


def progress_line():
    return json.dumps({"id": {"progress": {"opaqueCount": 1}}, "progress": {"stderr": "noise"}})


class TestBEPParsing(unittest.TestCase):
    def test_summary_label(self):
        self.assertEqual(
            parse_test_summary_label(json.loads(test_summary_line("//foo:bar"))), "//foo:bar"
        )
        self.assertIsNone(parse_test_summary_label(json.loads(test_result_line("//foo:bar"))))
        self.assertIsNone(parse_test_summary_label(json.loads(progress_line())))

    def test_is_filtered_event(self):
        self.assertTrue(is_filtered_event(json.loads(test_result_line("//a:b"))))
        self.assertTrue(is_filtered_event(json.loads(test_summary_line("//a:b"))))
        self.assertTrue(is_filtered_event(json.loads(started_line())))
        self.assertFalse(is_filtered_event(json.loads(progress_line())))


class TestBEPTail(unittest.TestCase):
    def setUp(self):
        fd, self.path = tempfile.mkstemp()
        os.close(fd)
        self.addCleanup(os.unlink, self.path)
        self.tail = BEPTail(self.path)

    def append(self, data):
        with open(self.path, "a") as f:
            f.write(data)

    def test_incremental_reads(self):
        self.append('{"a":1}\n{"b":2}\n')
        self.assertEqual(self.tail.read_new_lines(), ['{"a":1}', '{"b":2}'])
        self.assertEqual(self.tail.read_new_lines(), [])
        self.append('{"c":3}\n')
        self.assertEqual(self.tail.read_new_lines(), ['{"c":3}'])

    def test_partial_trailing_line_left_for_next_poll(self):
        self.append('{"a":1}\n{"partial"')
        self.assertEqual(self.tail.read_new_lines(), ['{"a":1}'])
        self.append(":2}\n")
        self.assertEqual(self.tail.read_new_lines(), ['{"partial":2}'])


class TestActivationRouter(unittest.TestCase):
    def make_router(self, known=("//a:a", "//b:b"), activate=None):
        self.uploads = []
        self.activations = []

        def upload(lines):
            self.uploads.append(list(lines))

        def default_activate(labels):
            self.activations.append(set(labels))
            return set(labels)

        return ActivationRouter(set(known), upload, activate or default_activate)

    def test_activates_completed_labels_once(self):
        router = self.make_router()
        router.ingest([test_result_line("//a:a"), test_summary_line("//a:a")])
        router.flush()
        self.assertEqual(self.activations, [{"//a:a"}])
        # A repeat flush with no new completions does nothing.
        router.flush()
        self.assertEqual(self.activations, [{"//a:a"}])
        self.assertEqual(router.activated, {"//a:a"})

    def test_snapshot_uploaded_before_activation_and_filtered(self):
        order = []
        router = ActivationRouter(
            {"//a:a"},
            upload_snapshot=lambda lines: order.append(("upload", list(lines))),
            activate=lambda labels: (order.append(("activate", set(labels))), labels)[1],
        )
        router.ingest(
            [
                started_line(),
                progress_line(),
                test_result_line("//a:a"),
                test_summary_line("//a:a"),
            ]
        )
        router.flush()
        self.assertEqual(order[0][0], "upload")
        self.assertEqual(order[1], ("activate", {"//a:a"}))
        # Progress events are filtered out of the snapshot.
        uploaded = [json.loads(line) for line in order[0][1]]
        self.assertTrue(all(is_filtered_event(e) for e in uploaded))
        self.assertEqual(len(uploaded), 3)

    def test_upload_failure_blocks_activation_and_retries(self):
        upload_calls = []

        def upload(lines):
            upload_calls.append(1)
            if len(upload_calls) == 1:
                raise RuntimeError("s3 down")

        router = ActivationRouter({"//a:a"}, upload, lambda labels: set(labels))
        router.ingest([test_summary_line("//a:a")])
        router.flush()
        self.assertEqual(router.pending, {"//a:a"})  # Not activated on failed upload.
        router.flush()  # Retry succeeds.
        self.assertEqual(router.pending, set())
        self.assertEqual(router.activated, {"//a:a"})

    def test_activation_failure_retried_next_flush(self):
        calls = []

        def activate(labels):
            calls.append(set(labels))
            if len(calls) == 1:
                raise RuntimeError("evergreen 500")
            return set(labels)

        router = self.make_router(activate=activate)
        router.ingest([test_summary_line("//a:a")])
        router.flush()
        self.assertEqual(router.pending, {"//a:a"})
        router.ingest([test_summary_line("//b:b")])
        router.flush()
        self.assertEqual(calls[1], {"//a:a", "//b:b"})
        self.assertEqual(router.pending, set())

    def test_partial_activation_success(self):
        router = self.make_router(activate=lambda labels: {"//a:a"})
        router.ingest([test_summary_line("//a:a"), test_summary_line("//b:b")])
        router.flush()
        self.assertEqual(router.activated, {"//a:a"})
        self.assertEqual(router.pending, {"//b:b"})

    def test_unknown_label_not_activated(self):
        router = self.make_router(known=("//a:a",))
        router.ingest([test_summary_line("//stranger:task")])
        router.flush()
        self.assertEqual(self.activations, [])
        self.assertEqual(router.pending, set())

    def test_unparseable_line_skipped(self):
        router = self.make_router()
        router.ingest(["not json", test_summary_line("//a:a")])
        router.flush()
        self.assertEqual(self.activations, [{"//a:a"}])


class TestWatch(unittest.TestCase):
    def test_final_pass_after_bazel_exits(self):
        """
        Events appearing right before/at bazel exit are still processed.

        Instead of a real bazel process, the `alive = set([1])` is used to mock the bazel process exit.
        """
        fd, path = tempfile.mkstemp()
        os.close(fd)
        self.addCleanup(os.unlink, path)

        activations = []
        router = ActivationRouter(
            {"//a:a"},
            lambda lines: None,
            lambda labels, wait=False: (activations.append((set(labels), wait)), labels)[1],
        )

        def sleep(_seconds):
            # bazel "exits" and its last events land while the watcher sleeps.
            with open(path, "a") as f:
                f.write(test_summary_line("//a:a") + "\n")
            alive.clear()

        alive = set([1])
        with patch(
            "buildscripts.stream_result_task_activation._pid_alive",
            side_effect=lambda pid: bool(alive),
        ):
            watch(BEPTail(path), router, bazel_pid=999999, poll_seconds=0, sleep=sleep)
        # The final pass waits for the completions it starts.
        self.assertEqual(activations, [({"//a:a"}, True)])


class TestMakeCompleter(unittest.TestCase):
    def setUp(self):
        self.evg_api = MagicMock()
        self.ctx = MagicMock()
        self.s3 = MagicMock()
        self.tasks = {name: self._task(name) for name in ("//a:a", "//b:b")}
        for target, name in [
            ("complete_target", "complete_target"),
            ("target_execution", "target_execution"),
        ]:
            patcher = patch(f"buildscripts.virtual_result_tasks.{target}")
            setattr(self, name, patcher.start())
            self.addCleanup(patcher.stop)
        self.complete_target.return_value = True
        self.target_execution.return_value = 0

    @staticmethod
    def _task(name):
        task = MagicMock()
        task.display_name = name
        task.task_id = f"id-{name}"
        return task

    def _completer(self, record_path=None):
        return make_completer(
            self.evg_api, self.ctx, self.tasks, self.s3, record_path=record_path, max_workers=2
        )

    def test_pushes_each_label(self):
        complete = self._completer()
        self.assertEqual(complete({"//a:a", "//b:b"}, wait=True), {"//a:a", "//b:b"})
        self.assertEqual(
            sorted(c.args[2].display_name for c in self.complete_target.call_args_list),
            ["//a:a", "//b:b"],
        )

    def test_failure_left_pending_and_retried_at_the_same_execution(self):
        """A retry pushes to the execution chosen by the first attempt."""
        self.complete_target.side_effect = [RuntimeError("push failed"), True]
        self.target_execution.return_value = 3
        record = os.path.join(tempfile.mkdtemp(), "streamed.txt")
        complete = self._completer(record)
        self.assertEqual(complete({"//a:a"}, wait=True), set())
        self.assertEqual(get_streamed_labels(record), set())
        self.assertEqual(complete({"//a:a"}, wait=True), {"//a:a"})
        self.assertEqual(get_streamed_labels(record), {"//a:a"})
        self.target_execution.assert_called_once()
        self.assertEqual([c.args[3] for c in self.complete_target.call_args_list], [3, 3])

    def test_held_labels_handled_but_not_recorded(self):
        """The end-of-run pass pushes held targets after generating their core analysis."""
        record = os.path.join(tempfile.mkdtemp(), "streamed.txt")
        self.complete_target.side_effect = lambda evg_api, ctx, task, execution, s3: (
            task.display_name != "//b:b"
        )
        complete = self._completer(record)
        self.assertEqual(complete({"//a:a", "//b:b"}, wait=True), {"//a:a", "//b:b"})
        self.assertEqual(get_streamed_labels(record), {"//a:a"})

    def test_nothing_recorded_without_a_record_path(self):
        complete = self._completer()
        self.assertEqual(complete({"//a:a"}, wait=True), {"//a:a"})

    def test_does_not_wait_for_labels_in_progress(self):
        """A slow target doesn't block the completions of targets that finish after it."""
        release = threading.Event()

        def complete_target(evg_api, ctx, task, execution, s3):
            if task.display_name == "//a:a":
                release.wait(10)
            return True

        self.complete_target.side_effect = complete_target
        complete = self._completer()
        complete({"//a:a"})
        # //a:a is still in progress, so it is neither returned nor started again.
        while (handled := complete({"//a:a", "//b:b"})) != {"//b:b"}:
            self.assertEqual(handled, set())
            time.sleep(0.01)
        release.set()
        self.assertEqual(complete({"//a:a"}, wait=True), {"//a:a"})
        self.assertEqual(
            sorted(c.args[2].display_name for c in self.complete_target.call_args_list),
            ["//a:a", "//b:b"],
        )


class TestEndOfRunSkipsStreamedTasks(unittest.TestCase):
    """The runner's end-of-run pass must not re-handle what the watcher already did.

    On a runner restart both paths restart already-activated tasks, so without the skip the
    end-of-run pass would restart every streamed task a second time and discard the run the
    watcher started — leaving the streaming with no effect at all.
    """

    def _run(self, streamed, execution, runner_ctx=None):
        tasks = []
        for name in ("//a:a", "//b:b"):
            task = MagicMock()
            task.display_name = name
            task.task_id = f"id-{name}"
            task.activated = True
            task.display_only = False
            task.tags = []
            tasks.append(task)

        evg_api = MagicMock()
        evg_api.version_by_id.return_value.build_variants_map = {"bv": "build1"}
        evg_api.tasks_by_build.return_value = tasks

        with patch(
            "buildscripts.evergreen_activate_result_tasks.get_streamed_labels",
            return_value=streamed,
        ):
            activate_result_task_group(
                "bv",
                "resmoke_tests",
                "v",
                evg_api,
                allow_restart=execution > 0,
                runner_ctx=runner_ctx,
            )
        return evg_api

    def test_streamed_tasks_not_restarted_again(self):
        evg_api = self._run({"//a:a"}, execution=1)
        evg_api.restart_task.assert_called_once_with("id-//b:b")

    def test_all_restarted_when_nothing_was_streamed(self):
        evg_api = self._run(set(), execution=1)
        self.assertEqual(
            sorted(c.args[0] for c in evg_api.restart_task.call_args_list),
            ["id-//a:a", "id-//b:b"],
        )

    def test_virtual_tasks_not_streamed_are_finalized(self):
        runner_ctx = MagicMock()
        with patch("buildscripts.virtual_result_tasks.finalize", return_value=[]) as finalize:
            evg_api = self._run({"//a:a"}, execution=1, runner_ctx=runner_ctx)
        (args,) = [c.args for c in finalize.call_args_list]
        self.assertIs(args[1], runner_ctx)
        self.assertEqual([task.display_name for task in args[2]], ["//b:b"])
        evg_api.activate_version_tasks.assert_not_called()
        evg_api.restart_task.assert_not_called()

    def test_tasks_that_fail_to_stage_are_activated(self):
        """Activated, a result task fetches its results on a host instead of staying unscheduled."""

        def finalize(evg_api, ctx, tasks):
            for task in tasks:
                task.activated = False
            return tasks

        with patch("buildscripts.virtual_result_tasks.finalize", side_effect=finalize):
            evg_api = self._run({"//a:a"}, execution=1, runner_ctx=MagicMock())
        evg_api.activate_version_tasks.assert_called_once_with(
            "v", [{"name": "bv", "tasks": ["//b:b"]}]
        )
        evg_api.restart_task.assert_not_called()


class TestGetStreamedLabels(unittest.TestCase):
    def test_missing_file_means_nothing_was_streamed(self):
        self.assertEqual(get_streamed_labels("/nonexistent/streamed.txt"), set())

    def test_blank_lines_ignored(self):
        fd, path = tempfile.mkstemp()
        self.addCleanup(os.unlink, path)
        with os.fdopen(fd, "w") as f:
            f.write("//a:a\n\n//b:b\n")
        self.assertEqual(get_streamed_labels(path), {"//a:a", "//b:b"})


if __name__ == "__main__":
    unittest.main()
