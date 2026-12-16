"""Unit tests for worker failures, stall detection, and index-inconsistency recovery in
buildscripts/resmokelib/testing/hooks/add_remove_shards.py."""

import logging
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock
from uuid import UUID

import pymongo.errors
from bson.binary import Binary
from bson.decimal128 import Decimal128
from pymongo import MongoClient
from pymongo.collection import Collection
from pymongo.database import Database

from buildscripts.resmokelib import errors
from buildscripts.resmokelib.testing.hooks import add_remove_shards
from buildscripts.resmokelib.testing.hooks import lifecycle as lifecycle_interface

COLLECTION_UUID = Binary.from_uuid(UUID("be557967-8f56-4561-ae8f-d0efbdce1535"))


def _make_thread(life_cycle=None):
    """Return a (_AddRemoveShardThread, mock_client) pair with all external I/O mocked."""
    mock_client = mock.MagicMock()
    # listShards is called during __init__ via _current_fixture_mode.
    mock_client.admin.command.return_value = {
        "shards": [{"_id": "shard-rs0"}, {"_id": "shard-rs1"}]
    }

    with mock.patch(
        "buildscripts.resmokelib.testing.fixtures.interface.build_client",
        return_value=mock_client,
    ):
        thread = add_remove_shards._AddRemoveShardThread(
            logger=logging.getLogger("test"),
            life_cycle=life_cycle or lifecycle_interface.FlagBasedThreadLifecycle(),
            fixture=mock.MagicMock(),
            auth_options=None,
            random_balancer_on=False,
            transition_configsvr=False,
            add_remove_random_shards=True,
            move_primary_comment=None,
            move_sessions_collection=False,
            transition_intervals=[10],
        )

    thread._client = mock_client
    return thread, mock_client


def _make_sharded_coll(namespace, num_chunks, *, key=None, uuid=None, timeseries_fields=None):
    """Build a minimal sharded-collection document as returned by _get_tracked_collections_on_shard."""
    collection = {
        "_id": namespace,
        "key": {"x": 1} if key is None else key,
        "chunksOnRemovedShard": [{"_id": i} for i in range(num_chunks)],
    }
    if uuid is not None:
        collection["uuid"] = uuid
    if timeseries_fields is not None:
        collection["timeseriesFields"] = timeseries_fields
    return collection


class TestHandleStalledShardedCollections(unittest.TestCase):
    def setUp(self):
        lifecycle = mock.MagicMock(spec=lifecycle_interface.FlagBasedThreadLifecycle)
        lifecycle.poll_for_idle_request.return_value = False
        self.thread, _ = _make_thread(life_cycle=lifecycle)

    def _call(self, sharded_colls):
        self.thread._handle_stalled_sharded_collections(sharded_colls, "shard-rs0")

    def test_initial_call_sets_state_without_incrementing(self):
        self._call([_make_sharded_coll("db.coll", 2)])
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)

    def test_counter_increments_when_state_is_unchanged(self):
        colls = [_make_sharded_coll("db.coll", 2)]
        self._call(colls)
        self._call(colls)
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 1)

    def test_counter_resets_when_chunk_count_decreases(self):
        self._call([_make_sharded_coll("db.coll", 2)])
        self._call([_make_sharded_coll("db.coll", 2)])  # counter = 1
        self._call([_make_sharded_coll("db.coll", 1)])  # chunk count changed
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)

    def test_counter_resets_when_collection_drains_completely(self):
        self._call([_make_sharded_coll("db.coll", 1)])
        self._call([_make_sharded_coll("db.coll", 1)])  # counter = 1
        self._call([])  # collection gone
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)

    def test_counter_resets_when_new_collection_appears(self):
        self._call([_make_sharded_coll("db.coll", 1)])
        self._call([_make_sharded_coll("db.coll", 1)])  # counter = 1
        self._call([_make_sharded_coll("db.coll", 1), _make_sharded_coll("db.other", 1)])
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)

    def test_check_not_triggered_before_threshold(self):
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        colls = [_make_sharded_coll("db.coll", 1)]
        # 1 call sets state; 9 more give counter 1..9 — none are multiples of 10.
        for _ in range(10):
            self._call(colls)
        self.thread._check_and_reshard_if_index_inconsistent.assert_not_called()

    def test_check_triggered_at_threshold(self):
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        colls = [_make_sharded_coll("db.coll", 1)]
        # 1 call sets state + 10 stalled rounds → counter hits 10.
        for _ in range(11):
            self._call(colls)
        self.thread._check_and_reshard_if_index_inconsistent.assert_called_once_with(
            colls[0], "shard-rs0"
        )

    def test_check_triggered_again_at_next_multiple_of_threshold(self):
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        colls = [_make_sharded_coll("db.coll", 1)]
        # 1 call sets state + 20 stalled rounds → triggered at counter 10 and 20.
        for _ in range(21):
            self._call(colls)
        self.assertEqual(self.thread._check_and_reshard_if_index_inconsistent.call_count, 2)

    def test_counter_stays_zero_when_no_collections_remain(self):
        # Prime the counter to a non-zero value, then drain all collections.
        colls = [_make_sharded_coll("db.coll", 1)]
        self._call(colls)
        self._call(colls)  # counter = 1
        self._call([])  # all drained — counter resets to 0
        # Subsequent calls with no collections must not increment the counter.
        for _ in range(15):
            self._call([])
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)

    def test_check_triggered_for_each_stalled_collection(self):
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        colls = [_make_sharded_coll("db.coll1", 1), _make_sharded_coll("db.coll2", 2)]
        for _ in range(11):
            self._call(colls)
        self.assertEqual(self.thread._check_and_reshard_if_index_inconsistent.call_count, 2)

    def test_empty_collections_on_first_call_leaves_counter_at_zero(self):
        # _prev_sharded_coll_state starts as None; the first call with no collections
        # (shard already fully drained) must set prev to an empty frozenset without
        # incrementing the counter or triggering any check.
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        self._call([])
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)
        self.assertEqual(self.thread._prev_sharded_coll_state, frozenset())
        self.thread._check_and_reshard_if_index_inconsistent.assert_not_called()

    def test_empty_first_call_then_nonempty_starts_fresh_tracking(self):
        # If the shard is empty on the very first poll and collections appear later,
        # the counter must start from 0 rather than treating the transition as a stall.
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()
        self._call([])
        self._call([_make_sharded_coll("db.coll", 1)])
        self.assertEqual(self.thread._sharded_colls_unchanged_rounds, 0)
        self.thread._check_and_reshard_if_index_inconsistent.assert_not_called()


class TestIdleRequestReceivedMidDraining(unittest.TestCase):
    """When in the middle of draining the resmoke runner has posted an idle_request, the hook must
    send an acknowledgement and shut down immediately.
    """

    def setUp(self):
        self.lifecycle = mock.MagicMock(spec=lifecycle_interface.FileBasedThreadLifecycle)
        self.thread, _ = _make_thread(life_cycle=self.lifecycle)
        self.thread._decommission_removed_shard = mock.MagicMock()
        self.thread._run_post_remove_shard_checks = mock.MagicMock()
        self.thread._check_and_reshard_if_index_inconsistent = mock.MagicMock()

    def test_run_skips_decommission_and_post_checks_when_transition_raises_idle(self):
        """Hook must skip decommissioning and post-checks when IdleRequestReceived raised while draining"""
        self.lifecycle.wait_for_action_permitted.side_effect = [True, False]
        self.lifecycle.wait_for_action_interval.return_value = None

        self.thread._pick_shard_to_add_remove = mock.MagicMock(
            return_value=("shard-rs0", "host:27017")
        )
        self.thread._transition_to_dedicated_or_remove_shard = mock.MagicMock(
            side_effect=add_remove_shards.IdleRequestReceived()
        )

        self.thread.run()

        self.thread._transition_to_dedicated_or_remove_shard.assert_called_once_with("shard-rs0")
        self.thread._decommission_removed_shard.assert_not_called()
        self.thread._run_post_remove_shard_checks.assert_not_called()

    def test_transition_raises_idle_request_received_when_lifecycle_signals_idle(self):
        """_transition_to_dedicated_or_remove_shard must raise IdleRequestReceived and send an acknowledgement when idle request received in the middle of the drain"""
        self.thread._is_fcv_at_least = mock.MagicMock(return_value=False)

        self.thread._client.admin.command.return_value = {
            "state": "ongoing",
            "dbsToMove": [],
            "note": "",
        }
        self.thread._get_tracked_collections_on_shard = mock.MagicMock(return_value=[])
        self.thread._get_untracked_collections_on_shard = mock.MagicMock(return_value=[])

        self.lifecycle.poll_for_idle_request.return_value = True

        with self.assertRaises(add_remove_shards.IdleRequestReceived):
            self.thread._transition_to_dedicated_or_remove_shard("shard-rs0")

        self.lifecycle.send_idle_acknowledgement.assert_called_once()


class TestAddRemoveShardThreadFailure(unittest.TestCase):
    def test_failure_is_reported_before_thread_exits(self):
        lifecycle = mock.MagicMock(spec=lifecycle_interface.FlagBasedThreadLifecycle)
        thread, _ = _make_thread(life_cycle=lifecycle)
        failure = RuntimeError("shard transition failed")
        thread._pick_shard_to_add_remove = mock.Mock(side_effect=failure)
        thread.logger = mock.Mock()

        thread.run()

        # Acknowledging idleness can unblock the test before the worker has fully exited.
        with mock.patch.object(thread, "is_alive", return_value=True):
            with self.assertRaisesRegex(errors.ServerFailure, "shard transition failed") as raised:
                thread.pause()
        self.assertIs(raised.exception.__cause__, failure)

    def test_failure_acknowledges_file_lifecycle_before_idle_request(self):
        with tempfile.TemporaryDirectory() as directory:
            action_files = lifecycle_interface.ActionFiles(
                *(str(Path(directory) / name) for name in ("permitted", "idle_request", "idle_ack"))
            )
            lifecycle = lifecycle_interface.FileBasedThreadLifecycle(action_files)
            thread, _ = _make_thread(life_cycle=lifecycle)
            thread._pick_shard_to_add_remove = mock.Mock(side_effect=RuntimeError("worker failed"))
            thread.logger = mock.Mock()
            Path(action_files.permitted).touch()

            thread.run()

            Path(action_files.idle_request).touch()
            self.assertTrue(Path(action_files.idle_ack).is_file())
            self.assertFalse(Path(action_files.permitted).exists())
            with self.assertRaisesRegex(errors.ServerFailure, "worker failed"):
                thread.pause()

    def test_stop_reports_worker_failure(self):
        lifecycle = lifecycle_interface.FlagBasedThreadLifecycle()
        thread, _ = _make_thread(life_cycle=lifecycle)
        thread._pick_shard_to_add_remove = mock.Mock(side_effect=RuntimeError("worker failed"))
        thread.logger = mock.Mock()
        lifecycle.mark_test_started()
        thread.start()
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive())

        with self.assertRaisesRegex(errors.ServerFailure, "worker failed"):
            thread.stop()

    def test_normal_stop_succeeds(self):
        thread, _ = _make_thread()
        thread.start()
        thread.stop()
        self.assertFalse(thread.is_alive())


class TestCheckAndReshardIfIndexInconsistent(unittest.TestCase):
    def setUp(self):
        self.thread, self.mock_client = _make_thread()
        self.thread._reshard_collection_off_shard = mock.MagicMock()
        self.db = self.mock_client["db"]
        self.db.command.side_effect = AssertionError("Use cursor_command for metadata checks")
        self.cursor = mock.MagicMock()
        self.db.cursor_command.return_value = self.cursor
        self.cursor.__enter__.return_value = self.cursor
        self.collection = _make_sharded_coll("db.coll", 1, uuid=COLLECTION_UUID)

    def _set_cmc_response(self, inconsistencies):
        self.cursor.__iter__.return_value = iter(inconsistencies)

    def _check(self):
        self.thread._check_and_reshard_if_index_inconsistent(self.collection, "shard-rs0")

    def test_reshards_when_index_inconsistency_found(self):
        self._set_cmc_response([{"type": "InconsistentIndex"}])
        self._check()
        self.db.cursor_command.assert_called_once_with(
            {"checkMetadataConsistency": "coll", "checkIndexes": True, "cursor": {}}
        )
        self.db.command.assert_not_called()
        self.cursor.__exit__.assert_called_once_with(None, None, None)
        self.thread._reshard_collection_off_shard.assert_called_once_with(
            "db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID
        )

    def test_reshards_when_index_inconsistency_in_later_batch(self):
        # The cursor yields individual results. Verify recovery finds an index
        # inconsistency even when the first result is a different inconsistency type.
        self._set_cmc_response([{"type": "MisplacedCollection"}, {"type": "InconsistentIndex"}])
        self._check()
        self.thread._reshard_collection_off_shard.assert_called_once_with(
            "db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID
        )

    def test_no_reshard_when_no_inconsistencies(self):
        self._set_cmc_response([])
        self._check()
        self.thread._reshard_collection_off_shard.assert_not_called()

    def test_no_reshard_for_unrelated_inconsistency_type(self):
        self._set_cmc_response([{"type": "MisplacedCollection"}])
        self._check()
        self.thread._reshard_collection_off_shard.assert_not_called()

    def test_no_reshard_when_cursor_creation_fails(self):
        for error in (
            pymongo.errors.OperationFailure("metadata check failed"),
            pymongo.errors.AutoReconnect("connection reset"),
            pymongo.errors.InvalidOperation("command does not return a cursor"),
        ):
            with self.subTest(error=error):
                self.db.cursor_command.side_effect = error
                with self.assertLogs(self.thread.logger, level="WARNING"):
                    self._check()
                self.thread._reshard_collection_off_shard.assert_not_called()

    def test_no_reshard_when_cursor_iteration_fails_after_a_match(self):
        def partial_response(error):
            yield {"type": "InconsistentIndex"}
            raise error

        for error in (
            pymongo.errors.CursorNotFound("cursor killed", code=43),
            pymongo.errors.AutoReconnect("connection reset"),
        ):
            with self.subTest(error=error):
                self._set_cmc_response(partial_response(error))
                self.cursor.__exit__.reset_mock()
                with self.assertLogs(self.thread.logger, level="WARNING"):
                    self._check()
                self.thread._reshard_collection_off_shard.assert_not_called()
                self.cursor.__exit__.assert_called_once_with(type(error), error, mock.ANY)


class TestStalledCollectionRecovery(unittest.TestCase):
    def setUp(self):
        self.thread, self.client = _make_thread()
        self.client.admin.command.reset_mock()
        self.db = self.client["db"]
        cursor = self.db.cursor_command.return_value.__enter__.return_value
        cursor.__iter__.return_value = [{"type": "InconsistentIndex"}]

    def _recover(self, catalog_name, key, timeseries_fields=None, *, uuid=COLLECTION_UUID):
        collection = _make_sharded_coll(
            "db." + catalog_name,
            1,
            key=key,
            uuid=uuid,
            timeseries_fields=timeseries_fields,
        )
        self.thread._handle_stalled_sharded_collections([collection], "shard-rs0")
        self.thread._sharded_colls_unchanged_rounds = self.thread._STALLED_DRAINING_THRESHOLD - 1
        self.thread._handle_stalled_sharded_collections([collection], "shard-rs0")

    def _assert_reshard_command(self, coll_name, logical_key):
        self.db.cursor_command.assert_called_once_with(
            {"checkMetadataConsistency": coll_name, "checkIndexes": True, "cursor": {}}
        )
        self.client.admin.command.assert_called_once_with(
            {
                "reshardCollection": "db." + coll_name,
                "key": logical_key,
                "forceRedistribution": True,
                "collectionUUID": COLLECTION_UUID,
            }
        )
        command = self.client.admin.command.call_args.args[0]
        self.assertEqual(list(command["key"].items()), list(logical_key.items()))

    def test_viewless_timeseries_translates_key_without_changing_namespace(self):
        self._recover("sensor.readings", {"meta": 1}, {"metaField": "hostId", "timeField": "t"})
        self._assert_reshard_command("sensor.readings", {"hostId": 1})

    def test_timeseries_key_shapes(self):
        for key, timeseries_fields, logical_key in (
            ({"meta": "hashed"}, {"metaField": "hostId", "timeField": "t"}, {"hostId": "hashed"}),
            (
                {"meta.a.b": "hashed", "control.min.t": 1},
                {"metaField": "hostId", "timeField": "t"},
                {"hostId.a.b": "hashed", "t": 1},
            ),
            ({"meta": 1}, {"metaField": "meta", "timeField": "t"}, {"meta": 1}),
            ({"control.min.t": 1}, {"timeField": "t"}, {"t": 1}),
            ({"control.min.t": Decimal128("1.00")}, {"timeField": "t"}, {"t": Decimal128("1.00")}),
        ):
            with self.subTest(key=key, timeseries_fields=timeseries_fields):
                self.db.cursor_command.reset_mock()
                self.client.admin.command.reset_mock()
                catalog_key = key.copy()
                self._recover("sensor", key, timeseries_fields)
                self._assert_reshard_command("sensor", logical_key)
                self.assertEqual(key, catalog_key)

    def test_regular_collection_with_bucket_like_fields_keeps_its_key(self):
        key = {"meta": "hashed", "control.min.time": 1}
        self._recover("sensor", key)
        self._assert_reshard_command("sensor", key)

    def test_untranslatable_timeseries_key_skips_recovery(self):
        for key, timeseries_fields in (
            ({"meta": 1}, {"timeField": "t"}),
            ({"control.min.t": 1}, {"timeField": "other"}),
            ({"control.max.t": 1}, {"timeField": "t"}),
            ({"control.min.t": "hashed"}, {"timeField": "t"}),
            ({"meta": -1}, {"metaField": "hostId", "timeField": "t"}),
            ({"meta": True}, {"metaField": "hostId", "timeField": "t"}),
            ({"meta": 1}, {"metaField": "hostId"}),
            ({}, {"timeField": "t"}),
        ):
            with self.subTest(key=key, timeseries_fields=timeseries_fields):
                self.client.admin.command.reset_mock()
                with self.assertLogs(self.thread.logger, level="WARNING"):
                    self._recover("sensor", key, timeseries_fields)
                self.client.admin.command.assert_not_called()

    def test_missing_collection_uuid_skips_recovery(self):
        with self.assertLogs(self.thread.logger, level="WARNING"):
            self._recover("sensor", {"x": 1}, uuid=None)
        self.client.admin.command.assert_not_called()

    def test_stale_collection_uuid_logs_a_warning(self):
        self.client.admin.command.side_effect = pymongo.errors.OperationFailure(
            "collection UUID does not match", code=361
        )
        with self.assertLogs(self.thread.logger, level="WARNING") as logs:
            self._recover("sensor", {"x": 1})
        self.assertIn("Skipping recovery for db.sensor: collection UUID mismatch", logs.output[0])

    def test_expected_reshard_errors_allow_recovery_to_continue(self):
        for code in (117, 26, 46, 338, 341):
            with self.subTest(code=code):
                self.client.admin.command.side_effect = pymongo.errors.OperationFailure(
                    "collection changed or reshard interrupted", code=code
                )
                with self.assertLogs(self.thread.logger, level="INFO") as logs:
                    self._recover("sensor", {"x": 1})
                self.assertIn("Ignoring expected error when resharding db.sensor", logs.output[-1])

    def test_unexpected_reshard_errors_propagate(self):
        for code in (20, 72, 118, 5914001, 99999):
            with self.subTest(code=code):
                error = pymongo.errors.OperationFailure("unexpected", code=code)
                self.client.admin.command.side_effect = error
                with self.assertRaises(pymongo.errors.OperationFailure) as raised:
                    self._recover("sensor", {"x": 1})
                self.assertIs(raised.exception, error)

    def test_new_recovery_errors_are_not_expected_for_move_collection(self):
        for code in (361, 117):
            with self.subTest(code=code):
                error = pymongo.errors.OperationFailure("concurrent DDL", code=code)
                self.assertFalse(self.thread._is_expected_move_collection_error(error, "db.sensor"))


class TestReshardCollectionOffShard(unittest.TestCase):
    def setUp(self):
        self.thread, self.mock_client = _make_thread()
        self.mock_client.admin.command.reset_mock()

    def _expected_cmd(self, namespace, shard_key):
        # The server's split policy (SamplingBasedSplitPolicy for range keys,
        # SplitPointsBasedSplitPolicy for hashed-prefix keys) calls
        # getAllNonDrainingShardIdsShuffled(), which excludes draining shards. So the hook
        # omits shardDistribution for all key types and lets the server choose recipients.
        return {
            "reshardCollection": namespace,
            "key": shard_key,
            "forceRedistribution": True,
            "collectionUUID": COLLECTION_UUID,
        }

    def test_issues_correct_reshard_command_for_range_key(self):
        self.thread._reshard_collection_off_shard("db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID)
        self.mock_client.admin.command.assert_called_once_with(
            self._expected_cmd("db.coll", {"x": 1})
        )

    def test_issues_correct_reshard_command_for_hashed_key(self):
        self.thread._reshard_collection_off_shard(
            "db.coll", {"x": "hashed"}, "shard-rs0", COLLECTION_UUID
        )
        self.mock_client.admin.command.assert_called_once_with(
            self._expected_cmd("db.coll", {"x": "hashed"})
        )

    def test_issues_correct_reshard_command_for_compound_key(self):
        self.thread._reshard_collection_off_shard(
            "db.coll", {"a": 1, "b": 1}, "shard-rs0", COLLECTION_UUID
        )
        self.mock_client.admin.command.assert_called_once_with(
            self._expected_cmd("db.coll", {"a": 1, "b": 1})
        )

    def test_ignores_reshard_collection_aborted(self):
        self.mock_client.admin.command.side_effect = pymongo.errors.OperationFailure(
            "aborted",
            code=add_remove_shards._AddRemoveShardThread._RESHARD_COLLECTION_ABORTED,
        )
        self.thread._reshard_collection_off_shard("db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID)

    def test_ignores_reshard_collection_in_progress(self):
        self.mock_client.admin.command.side_effect = pymongo.errors.OperationFailure(
            "in progress",
            code=add_remove_shards._AddRemoveShardThread._RESHARD_COLLECTION_IN_PROGRESS,
        )
        self.thread._reshard_collection_off_shard("db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID)

    def test_raises_on_unexpected_error(self):
        self.mock_client.admin.command.side_effect = pymongo.errors.OperationFailure(
            "unexpected", code=99999
        )
        with self.assertRaises(pymongo.errors.OperationFailure):
            self.thread._reshard_collection_off_shard(
                "db.coll", {"x": 1}, "shard-rs0", COLLECTION_UUID
            )


class TestDrainCollectionEnumeration(unittest.TestCase):
    def setUp(self) -> None:
        self.catalog_collections = mock.create_autospec(Collection, instance=True, spec_set=True)
        self.catalog_databases = mock.create_autospec(Collection, instance=True, spec_set=True)
        self.db = mock.create_autospec(Database, instance=True, spec_set=True)
        self.client = mock.create_autospec(MongoClient, instance=True, spec_set=True)
        # MongoClient exposes .config dynamically rather than as a class attribute.
        self.client.mock_add_spec([*dir(MongoClient), "config"], spec_set=True)
        self.client.config = SimpleNamespace(
            collections=self.catalog_collections, databases=self.catalog_databases
        )
        self.client.get_database.side_effect = [self.db]
        self.thread = add_remove_shards._AddRemoveShardThread.__new__(
            add_remove_shards._AddRemoveShardThread
        )
        self.thread._client = self.client

    def test_tracked_candidates_skip_only_resharding_collections(self) -> None:
        regular = {"_id": "test.regular"}
        buckets = {"_id": "test.system.buckets.ts"}
        embedded = {"_id": "test.archive.system.resharding.audit"}
        self.catalog_collections.aggregate.side_effect = [
            [
                regular,
                buckets,
                embedded,
                {"_id": "test.system.resharding.deadbeef"},
                {"_id": "test.system.buckets.resharding.deadbeef"},
            ]
        ]

        self.assertEqual(
            self.thread._get_tracked_collections_on_shard("shard-rs0"),
            [regular, buckets, embedded],
        )
        self.catalog_collections.aggregate.assert_called_once()

    def test_untracked_candidates_skip_resharding_before_catalog_lookup(self) -> None:
        self.catalog_databases.aggregate.side_effect = [[{"_id": "test"}]]
        self.db.list_collections.side_effect = [
            [
                {"name": "regular"},
                {"name": "system.resharding.deadbeef"},
                {"name": "archive.system.resharding.audit"},
            ]
        ]
        self.catalog_collections.find_one.side_effect = [None, None]

        self.assertEqual(
            self.thread._get_untracked_collections_on_shard("shard-rs0"),
            [
                {"name": "regular", "_id": "test.regular"},
                {
                    "name": "archive.system.resharding.audit",
                    "_id": "test.archive.system.resharding.audit",
                },
            ],
        )
        self.catalog_databases.aggregate.assert_called_once_with(
            [{"$match": {"primary": "shard-rs0"}}]
        )
        self.client.get_database.assert_called_once_with("test")
        self.db.list_collections.assert_called_once_with(
            filter={"name": {"$not": {"$regex": r".*system\.buckets.*"}}}
        )
        self.assertEqual(
            self.catalog_collections.method_calls,
            [
                mock.call.find_one({"_id": "test.regular"}),
                mock.call.find_one({"_id": "test.archive.system.resharding.audit"}),
            ],
        )


if __name__ == "__main__":
    unittest.main()
