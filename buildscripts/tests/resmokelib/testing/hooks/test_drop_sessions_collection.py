"""Unit tests for the sessions collection drop hook."""

import logging
import unittest
from unittest import mock

from pymongo.errors import OperationFailure

from buildscripts.resmokelib import errors
from buildscripts.resmokelib.testing.fixtures import replicaset, shardedcluster
from buildscripts.resmokelib.testing.hooks import drop_sessions_collection
from buildscripts.resmokelib.testing.hooks import lifecycle as lifecycle_interface


class TestShardedSessionsCollectionDrop(unittest.TestCase):
    def setUp(self) -> None:
        self.calls = mock.Mock()
        self.fixture = mock.Mock(spec=shardedcluster.ShardedClusterFixture)
        config_primary, config_secondary = mock.Mock(), mock.Mock()
        self.fixture.configsvr = mock.Mock()
        self.fixture.configsvr.nodes = [config_primary, config_secondary]
        self.fixture.configsvr.get_primary.return_value = config_primary
        config_primary.mongo_client.return_value.admin.command = self.calls.primary
        config_secondary.mongo_client.return_value.admin.command = self.calls.secondary
        self.calls.primary.side_effect = [
            None,
            OperationFailure("Refresh blocked", code=117),
            None,
        ]
        mongos = mock.Mock()
        self.fixture.mongos = [mongos]
        mongos.mongo_client.return_value.get_database.return_value.command = self.calls.drop
        self.thread = drop_sessions_collection._DropSessionsCollectionThread(
            logging.getLogger("test"),
            lifecycle_interface.FlagBasedThreadLifecycle(),
            self.fixture,
        )
        check_patch = mock.patch.object(
            self.thread, "_check_metadata_consistency", self.calls.check
        )
        check_patch.start()
        self.addCleanup(check_patch.stop)
        self.failpoint_on = {
            "configureFailPoint": "preventSessionsCollectionSharding",
            "mode": "alwaysOn",
        }
        self.failpoint_off = {**self.failpoint_on, "mode": "off"}

    def test_blocks_refresh_across_drop_retries_and_metadata_checks(self) -> None:
        self.calls.drop.side_effect = [OperationFailure("Primary stepped down", code=189), None]

        self.thread._drop_sessions_collection(self.fixture)

        self.assertEqual(
            self.calls.mock_calls,
            [
                mock.call.primary(self.failpoint_on),
                mock.call.secondary(self.failpoint_on),
                mock.call.primary({"refreshLogicalSessionCacheNow": 1}),
                mock.call.check(self.fixture, "beforeDrop"),
                mock.call.drop({"drop": "system.sessions"}),
                mock.call.drop({"drop": "system.sessions"}),
                mock.call.check(self.fixture, "afterDrop"),
                mock.call.primary(self.failpoint_off),
                mock.call.secondary(self.failpoint_off),
            ],
        )

    def test_unblocks_refresh_on_drop_failure(self) -> None:
        self.calls.drop.side_effect = OperationFailure("Unauthorized", code=13)

        with self.assertRaisesRegex(OperationFailure, "Unauthorized"):
            self.thread._drop_sessions_collection(self.fixture)

        self.calls.primary.assert_called_with(self.failpoint_off)
        self.calls.secondary.assert_called_with(self.failpoint_off)


class TestCheckMetadataConsistency(unittest.TestCase):
    def setUp(self):
        self.fixture = mock.MagicMock(spec=shardedcluster.ShardedClusterFixture)
        self.fixture.mongos = [mock.MagicMock()]
        self.fixture.get_driver_connection_url.return_value = "mongodb://localhost:20000"
        self.fixture.get_shell_connection_url.return_value = "mongodb://localhost:20001"
        self.thread = drop_sessions_collection._DropSessionsCollectionThread(
            logging.getLogger("test"),
            lifecycle_interface.FlagBasedThreadLifecycle(),
            self.fixture,
        )
        self.shell_program = mock.patch.object(
            drop_sessions_collection.core.programs, "mongo_shell_program"
        ).start()
        self.addCleanup(mock.patch.stopall)
        self.shell_program.return_value.wait.return_value = 0

    def test_uses_shell_connection_url(self):
        """The shell must use its gRPC port rather than the driver's MongoDB port."""
        self.thread._check_metadata_consistency(self.fixture, "beforeDrop")

        self.assertEqual(
            self.shell_program.call_args.kwargs["connection_string"],
            "mongodb://localhost:20001",
        )
        self.shell_program.return_value.start.assert_called_once_with()
        self.shell_program.return_value.wait.assert_called_once_with()

    def test_disables_index_checks_in_hook_shell(self):
        """Preserve the previous cluster check without enabling cross-shard index checks."""
        self.thread._check_metadata_consistency(self.fixture, "beforeDrop")

        shell_options = self.shell_program.call_args.kwargs
        self.assertEqual(
            shell_options.get("global_vars"),
            {"TestData": {"skipCheckingIndexesConsistentAcrossCluster": True}},
        )
        self.assertIn("MetadataConsistencyChecker.run(db.getMongo());", shell_options["eval"])

    def test_failed_check_raises_server_failure(self):
        self.shell_program.return_value.wait.return_value = 1

        with self.assertRaisesRegex(errors.ServerFailure, "phase=afterDrop"):
            self.thread._check_metadata_consistency(self.fixture, "afterDrop")

    def test_skips_replica_set(self):
        fixture = mock.MagicMock(spec=replicaset.ReplicaSetFixture)

        self.thread._check_metadata_consistency(fixture, "beforeDrop")

        self.shell_program.assert_not_called()

    def test_skips_cluster_without_mongos(self):
        self.fixture.mongos = []

        self.thread._check_metadata_consistency(self.fixture, "beforeDrop")

        self.shell_program.assert_not_called()
