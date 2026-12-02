"""Unit tests for buildscripts/resmokelib/testing/hooks/rotate_parallel_query_params.py."""

import collections
import random
import threading
import time
import unittest

import mock
from pymongo.errors import (
    AutoReconnect,
    NetworkTimeout,
    NotPrimaryError,
    ServerSelectionTimeoutError,
)

from buildscripts.resmokelib import errors
from buildscripts.resmokelib.testing.fixtures import replicaset, shardedcluster, standalone
from buildscripts.resmokelib.testing.hooks import lifecycle as lifecycle_interface
from buildscripts.resmokelib.testing.hooks import rotate_parallel_query_params as _rotate


def _mongod(port):
    node = mock.Mock(spec=standalone.MongoDFixture)
    node.port = port
    return node


def _replica_set(*ports):
    rs = mock.Mock(spec=replicaset.ReplicaSetFixture)
    rs.nodes = [_mongod(port) for port in ports]
    return rs


def _sharded_cluster(shards, configsvr, config_shard=None):
    cluster = mock.Mock(spec=shardedcluster.ShardedClusterFixture)
    cluster.shards = shards
    cluster.configsvr = configsvr
    cluster.config_shard = config_shard
    cluster.mongos = [mock.Mock(spec=shardedcluster._MongoSFixture)]
    return cluster


def _ports(nodes):
    return [node.port for node in nodes]


class TestGenerateParallelQueryParams(unittest.TestCase):
    def test_sets_every_knob_to_an_allowed_value(self):
        rng = random.Random(0)
        for _ in range(200):
            params = _rotate.generate_parallel_query_params(rng)
            self.assertEqual(params.keys(), _rotate.PARALLEL_QUERY_PARAM_CHOICES.keys())
            for name, value in params.items():
                self.assertIn(value, _rotate.PARALLEL_QUERY_PARAM_CHOICES[name])

    def test_draws_every_allowed_value(self):
        rng = random.Random(0)
        seen = collections.defaultdict(set)
        for _ in range(2000):
            for name, value in _rotate.generate_parallel_query_params(rng).items():
                seen[name].add(value)
        for name, choices in _rotate.PARALLEL_QUERY_PARAM_CHOICES.items():
            self.assertEqual(seen[name], set(choices), name)

    def test_same_seed_gives_same_sequence(self):
        rng1 = random.Random(12345)
        rng2 = random.Random(12345)
        for _ in range(50):
            self.assertEqual(
                _rotate.generate_parallel_query_params(rng1),
                _rotate.generate_parallel_query_params(rng2),
            )


class TestFindMongods(unittest.TestCase):
    def test_standalone(self):
        node = _mongod(20000)
        self.assertEqual(_rotate.find_mongods(node), [node])

    def test_replica_set_returns_every_node(self):
        rs = _replica_set(20000, 20001, 20002)
        self.assertEqual(_ports(_rotate.find_mongods(rs)), [20000, 20001, 20002])

    def test_sharded_cluster_includes_shards_and_config_server_but_not_mongos(self):
        cluster = _sharded_cluster(
            shards=[_replica_set(20000, 20001), _replica_set(20002, 20003)],
            configsvr=_replica_set(20004),
        )
        self.assertEqual(_ports(_rotate.find_mongods(cluster)), [20000, 20001, 20002, 20003, 20004])

    def test_sharded_cluster_with_config_shard_lists_config_server_once(self):
        config_shard = _replica_set(20000, 20001)
        cluster = _sharded_cluster(
            shards=[config_shard, _replica_set(20002, 20003)],
            configsvr=config_shard,
            config_shard=0,
        )
        self.assertEqual(_ports(_rotate.find_mongods(cluster)), [20000, 20001, 20002, 20003])

    def test_mongos_alone_has_no_mongods(self):
        self.assertEqual(_rotate.find_mongods(mock.Mock(spec=shardedcluster._MongoSFixture)), [])


class TestSetParallelQueryParams(unittest.TestCase):
    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_sends_one_set_parameter_per_node(self, build_hook_client):
        clients = {}

        def make_client(node, auth_options, **kwargs):
            client = mock.MagicMock()
            client.__enter__.return_value = client
            clients[node.port] = client
            return client

        build_hook_client.side_effect = make_client
        nodes = [_mongod(port) for port in (20000, 20001, 20002)]

        sent = _rotate.set_parallel_query_params(
            mock.Mock(), nodes, random.Random(7), auth_options={"user": "u"}
        )

        self.assertEqual(sorted(sent.keys()), [20000, 20001, 20002])
        for port, client in clients.items():
            client.admin.command.assert_called_once_with("setParameter", 1, **sent[port])
            client.__exit__.assert_called_once()
        for call in build_hook_client.call_args_list:
            self.assertEqual(call.kwargs["auth_options"], {"user": "u"})
            self.assertEqual(call.kwargs["socketTimeoutMS"], 30000)

    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_draws_values_independently_for_each_node(self, build_hook_client):
        client = mock.MagicMock()
        client.__enter__.return_value = client
        build_hook_client.return_value = client
        nodes = [_mongod(20000 + i) for i in range(10)]

        sent = _rotate.set_parallel_query_params(mock.Mock(), nodes, random.Random(3), None)

        distinct = {tuple(sorted(params.items())) for params in sent.values()}
        self.assertGreater(len(distinct), 1)

    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_propagates_set_parameter_failure(self, build_hook_client):
        client = mock.MagicMock()
        client.__enter__.return_value = client
        client.admin.command.side_effect = RuntimeError("unknown parameter")
        build_hook_client.return_value = client

        with self.assertRaises(RuntimeError):
            _rotate.set_parallel_query_params(mock.Mock(), [_mongod(20000)], random.Random(0), None)

    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_skips_nodes_that_do_not_respond(self, build_hook_client):
        def make_client(node, auth_options, **kwargs):
            client = mock.MagicMock()
            client.__enter__.return_value = client
            if node.port == 20001:
                client.admin.command.side_effect = ServerSelectionTimeoutError("timed out")
            elif node.port == 20002:
                client.admin.command.side_effect = AutoReconnect("connection reset")
            return client

        build_hook_client.side_effect = make_client
        logger = mock.Mock()
        nodes = [_mongod(port) for port in (20000, 20001, 20002, 20003)]

        sent = _rotate.set_parallel_query_params(logger, nodes, random.Random(5), None)

        self.assertEqual(sorted(sent.keys()), [20000, 20003])
        self.assertEqual(logger.warning.call_count, 2)

    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_skips_nodes_that_are_shutting_down(self, build_hook_client):
        # pymongo raises NotPrimaryError for ShutdownInProgress, InterruptedAtShutdown and
        # InterruptedDueToReplStateChange replies.
        def make_client(node, auth_options, **kwargs):
            client = mock.MagicMock()
            client.__enter__.return_value = client
            if node.port == 20001:
                client.admin.command.side_effect = NotPrimaryError(
                    "shutting down", {"ok": 0, "code": 91}
                )
            return client

        build_hook_client.side_effect = make_client
        logger = mock.Mock()
        nodes = [_mongod(port) for port in (20000, 20001, 20002)]

        sent = _rotate.set_parallel_query_params(logger, nodes, random.Random(5), None)

        self.assertEqual(sorted(sent.keys()), [20000, 20002])
        self.assertEqual(logger.warning.call_count, 1)


class TestLogCurrentParams(unittest.TestCase):
    @mock.patch.object(_rotate.fixture_interface, "build_hook_client")
    def test_logs_each_node_with_a_socket_timeout(self, build_hook_client):
        def make_client(node, auth_options, **kwargs):
            client = mock.MagicMock()
            client.__enter__.return_value = client
            if node.port == 20001:
                client.admin.command.side_effect = NetworkTimeout("timed out")
            else:
                client.admin.command.return_value = {"internalQueryMaxDegreeOfParallelism": 2}
            return client

        build_hook_client.side_effect = make_client
        logger = mock.Mock()
        hook = _rotate.RotateParallelQueryParams(logger, mock.Mock())
        hook._mongods = [_mongod(20000), _mongod(20001)]

        hook._log_current_params()

        self.assertEqual(build_hook_client.call_count, 2)
        for call in build_hook_client.call_args_list:
            self.assertEqual(call.kwargs["socketTimeoutMS"], 30000)
        logger.info.assert_called_once()
        logger.warning.assert_called_once()


class _PausedRightAfterPermission(lifecycle_interface.FlagBasedThreadLifecycle):
    """Lifecycle where pause() marks the test finished just after the worker got permission."""

    def __init__(self):
        super().__init__()
        self.permission_granted = threading.Event()

    def wait_for_action_permitted(self):
        permitted = super().wait_for_action_permitted()
        if permitted and not self.permission_granted.is_set():
            self.mark_test_finished()
            self.permission_granted.set()
        return permitted


def _wait_for(condition, timeout_secs=10):
    deadline = time.time() + timeout_secs
    while not condition():
        if time.time() > deadline:
            raise AssertionError("condition not met in time")
        time.sleep(0.01)


@mock.patch.object(_rotate, "set_parallel_query_params")
class TestRotateParallelQueryParamsThread(unittest.TestCase):
    def _make_thread(self, lifecycle=None):
        lifecycle = lifecycle or lifecycle_interface.FlagBasedThreadLifecycle()
        thread = _rotate._RotateParallelQueryParamsThread(
            mock.Mock(), [], random.Random(0), 0, lifecycle
        )
        thread._pause_timeout_secs = 10
        thread._stop_timeout_secs = 10
        return thread

    def test_does_not_start_a_cycle_when_paused_after_permission(self, set_params):
        lifecycle = _PausedRightAfterPermission()
        thread = self._make_thread(lifecycle)
        thread.start()
        thread.resume()
        self.assertTrue(lifecycle.permission_granted.wait(10))

        thread.pause()
        thread.stop()

        set_params.assert_not_called()

    def test_setter_failure_is_reported_by_pause_and_stop(self, set_params):
        set_params.side_effect = RuntimeError("setParameter failed")
        thread = self._make_thread()
        thread.start()
        thread.resume()
        _wait_for(lambda: thread._thread_state.describe()[0] == "failed")

        with self.assertRaises(errors.ServerFailure):
            thread.pause()
        with self.assertRaises(errors.ServerFailure):
            thread.stop()

    def test_stops_an_idle_worker(self, set_params):
        thread = self._make_thread()
        thread.start()

        thread.stop()

        self.assertFalse(thread.is_alive())
        set_params.assert_not_called()

    def test_stop_times_out_when_a_cycle_does_not_finish(self, set_params):
        entered, release = threading.Event(), threading.Event()

        def block(*args, **kwargs):
            entered.set()
            release.wait(10)

        set_params.side_effect = block
        thread = self._make_thread()
        thread._stop_timeout_secs = 0.2
        thread.start()
        thread.resume()
        self.assertTrue(entered.wait(10))

        try:
            with self.assertRaisesRegex(errors.ServerFailure, "Timed out"):
                thread.stop()
        finally:
            release.set()
            thread.join(10)


if __name__ == "__main__":
    unittest.main()
