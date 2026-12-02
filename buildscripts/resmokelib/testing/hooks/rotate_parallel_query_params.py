"""
Hook that periodically sets the parallel query parameters on every mongod to new random values.

Each mongod gets its own values, so the shards of a sharded cluster and the members of a replica set
usually run with different settings at the same time. The hook only runs while a test is running.
"""

import random
import sys
import threading
import time

from pymongo.errors import ConnectionFailure

from buildscripts.resmokelib import errors
from buildscripts.resmokelib.testing.fixtures import interface as fixture_interface
from buildscripts.resmokelib.testing.fixtures import replicaset, shardedcluster, standalone
from buildscripts.resmokelib.testing.hooks import interface
from buildscripts.resmokelib.testing.hooks import lifecycle as lifecycle_interface

# The values each parameter can take, mapped to their relative weights.
PARALLEL_QUERY_PARAM_CHOICES: dict[str, dict[bool | int, int]] = {
    "internalQueryEnableParallelQuery": {True: 9, False: 1},
    "internalQueryMaxDegreeOfParallelism": {1: 1, 2: 1, 3: 1, 4: 1, 8: 1},
    "internalQuerySBEExchangeMaxWorkers": {0: 1, 1: 2, 2: 2, 4: 2, 64: 3},
}

CLIENT_SOCKET_TIMEOUT_MS = 30000


def generate_parallel_query_params(rng: random.Random) -> dict[str, bool | int]:
    """Return a random value for every parameter in PARALLEL_QUERY_PARAM_CHOICES."""
    return {
        name: rng.choices(list(choices), weights=list(choices.values()))[0]
        for name, choices in PARALLEL_QUERY_PARAM_CHOICES.items()
    }


def find_mongods(fixture) -> list:
    """Return every mongod node in 'fixture', skipping mongos, which runs no parallel plans."""
    if isinstance(fixture, standalone.MongoDFixture):
        return [fixture]
    if isinstance(fixture, replicaset.ReplicaSetFixture):
        return list(fixture.nodes)
    if isinstance(fixture, shardedcluster.ShardedClusterFixture):
        mongods = []
        for shard in fixture.shards:
            mongods.extend(find_mongods(shard))
        # A config shard is already in 'fixture.shards'.
        if fixture.config_shard is None:
            mongods.extend(find_mongods(fixture.configsvr))
        return mongods
    return []


def set_parallel_query_params(logger, mongods, rng: random.Random, auth_options) -> dict:
    """Set new random parallel query parameters on each node. Return them keyed by port.

    A node that cannot be reached is skipped until the next round: slow builds can stop responding
    for longer than the client timeout, and the hook is not the place to detect hangs. That includes
    a node that is shutting down or stepping down, which pymongo reports as NotPrimaryError, a
    ConnectionFailure. Any other error reply, such as a rejected parameter, means the suite is
    misconfigured and is raised.
    """
    sent = {}
    for node in mongods:
        params = generate_parallel_query_params(rng)
        logger.info("Setting parallel query parameters on port %d: %s", node.port, params)
        try:
            with fixture_interface.build_hook_client(
                node, auth_options=auth_options, socketTimeoutMS=CLIENT_SOCKET_TIMEOUT_MS
            ) as client:
                client.admin.command("setParameter", 1, **params)
        except ConnectionFailure as err:
            logger.warning("Skipping port %d this round, it did not respond: %s", node.port, err)
            continue
        sent[node.port] = params
    return sent


class RotateParallelQueryParams(interface.Hook):
    """Periodically sets the parallel query parameters on every mongod to random values."""

    DESCRIPTION = "Periodically sets the parallel query parameters on every mongod to random values"
    IS_BACKGROUND = True

    def __init__(self, hook_logger, fixture, seed=None, period_secs=5, auth_options=None):
        """Initialize the RotateParallelQueryParams hook.

        Args:
            hook_logger: the logger instance for this hook.
            fixture: the target fixture (standalone, replica set, sharded cluster, or multi-cluster fixture).
            seed: the random seed to use. A random one is chosen and logged if not given.
            period_secs: how often to set new values, in seconds.
            auth_options: dictionary of auth options.
        """
        interface.Hook.__init__(self, hook_logger, fixture, RotateParallelQueryParams.DESCRIPTION)
        self._seed = seed if seed is not None else random.randrange(sys.maxsize)
        self._period_secs = period_secs
        self._auth_options = auth_options
        self._mongods = []
        self._thread = None

    def before_suite(self, test_report):
        """Find the mongod nodes and start the thread that sets the parameters."""
        for cluster in self.fixture.get_testable_clusters():
            self._mongods.extend(find_mongods(cluster))
        self.logger.info(
            "Setting random parallel query parameters on %d mongod nodes every %d seconds. The seed"
            " is %d.",
            len(self._mongods),
            self._period_secs,
            self._seed,
        )
        self._thread = _RotateParallelQueryParamsThread(
            self.logger,
            self._mongods,
            random.Random(self._seed),
            self._period_secs,
            lifecycle_interface.FlagBasedThreadLifecycle(),
            self._auth_options,
        )
        self._thread.start()

    def after_suite(self, test_report, teardown_flag=None):
        """Stop the thread."""
        if self._thread:
            self._thread.stop()

    def before_test(self, test, test_report):
        """Log the parameters the test starts with, then let the thread run."""
        self._log_current_params()
        self._thread.pause()
        self._thread.resume()

    def after_test(self, test, test_report):
        """Stop the thread from changing parameters between tests, then log the final values."""
        self._thread.pause()
        self._log_current_params()

    def _log_current_params(self):
        for node in self._mongods:
            try:
                with fixture_interface.build_hook_client(
                    node,
                    auth_options=self._auth_options,
                    socketTimeoutMS=CLIENT_SOCKET_TIMEOUT_MS,
                ) as client:
                    result = client.admin.command(
                        "getParameter", 1, **dict.fromkeys(PARALLEL_QUERY_PARAM_CHOICES, 1)
                    )
                current = {name: result.get(name) for name in PARALLEL_QUERY_PARAM_CHOICES}
                self.logger.info("Parallel query parameters on port %d: %s", node.port, current)
            except Exception as err:
                self.logger.warning("Failed to getParameter from port %d: %s", node.port, err)


class _RotateParallelQueryParamsThread(threading.Thread):
    def __init__(self, logger, mongods, rng, period_secs, lifecycle, auth_options=None):
        threading.Thread.__init__(self, name="RotateParallelQueryParamsThread")
        self.daemon = True
        self.logger = logger
        self._mongods = mongods
        self._rng = rng
        self._period_secs = period_secs
        self.__lifecycle = lifecycle
        self._auth_options = auth_options
        self._last_exec = time.time()

        self._pause_timeout_secs = fixture_interface.ReplFixture.AWAIT_REPL_TIMEOUT_MINS * 60
        self._stop_timeout_secs = fixture_interface.ReplFixture.AWAIT_REPL_TIMEOUT_MINS * 60
        self._thread_state = lifecycle_interface.HookThreadState()

    def run(self):
        """Execute the thread."""
        try:
            while True:
                self._thread_state.mark_idle("waiting_for_action_permitted")
                if not self.__lifecycle.wait_for_action_permitted():
                    self._thread_state.mark_stopped("lifecycle_stop_requested")
                    break

                self._thread_state.mark_running("rotate_parallel_query_params_cycle")

                if self.__lifecycle.poll_for_idle_request():
                    self._thread_state.set_phase("sending_idle_acknowledgement")
                    self.__lifecycle.send_idle_acknowledgement()
                    continue

                if time.time() - self._last_exec >= self._period_secs:
                    self._thread_state.set_phase("do_set_parameter")
                    set_parallel_query_params(
                        self.logger, self._mongods, self._rng, self._auth_options
                    )
                    self._last_exec = time.time()

                if self.__lifecycle.poll_for_idle_request():
                    self._thread_state.set_phase("sending_idle_acknowledgement")
                    self.__lifecycle.send_idle_acknowledgement()
                    continue

                wait_secs = max(0, self._period_secs - (time.time() - self._last_exec))
                self._thread_state.mark_idle("waiting_for_action_interval")
                self.__lifecycle.wait_for_action_interval(wait_secs)
        except Exception as err:
            self.logger.exception("RotateParallelQueryParamsThread threw exception")
            self._thread_state.mark_failed(err, "run_loop")
        finally:
            state, _phase = self._thread_state.describe()
            if state not in ("failed", "stopped"):
                self._thread_state.mark_stopped("run_loop_exited")

    def stop(self):
        """Stop the thread."""
        self._thread_state.mark_stopping("stop_requested")
        self.__lifecycle.stop()
        # Unpause to allow the thread to finish.
        self.resume()
        self.join(self._stop_timeout_secs)
        if self.is_alive():
            state, phase = self._thread_state.describe()
            raise errors.ServerFailure(
                "Timed out waiting for RotateParallelQueryParamsThread to stop; "
                f"state={state}, phase={phase}, timeout={self._stop_timeout_secs}s."
            )
        self._thread_state.assert_healthy(
            self.is_alive(), "rotateParallelQueryParams", allow_stopped=True
        )

    def pause(self):
        """Wait until the thread is not setting parameters, then keep it from setting more."""
        self.__lifecycle.mark_test_finished()
        self._thread_state.wait_until_idle(self._pause_timeout_secs, "rotateParallelQueryParams")
        self._thread_state.assert_healthy(self.is_alive(), "rotateParallelQueryParams")

        for node in self._mongods:
            if not node.is_running():
                raise errors.ServerFailure(
                    f"mongod on port {node.port} was expected to be running in"
                    " RotateParallelQueryParams, but wasn't."
                )

    def resume(self):
        """Let the thread set parameters again."""
        self.__lifecycle.mark_test_started()
