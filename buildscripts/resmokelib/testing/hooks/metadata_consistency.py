"""Test hook to check the sharding metadata consistency of a sharded cluster."""

import copy
import os.path
import sys

import buildscripts.util.testname as testname_utils
from buildscripts.resmokelib import errors
from buildscripts.resmokelib.testing.fixtures import multi_sharded_cluster, shardedcluster
from buildscripts.resmokelib.testing.hooks import jsfile
from buildscripts.resmokelib.testing.hooks.background_job import (
    _BackgroundJob,
    _ContinuousDynamicJSTestCase,
)
from buildscripts.resmokelib.utils import jscomment

_IS_WINDOWS = sys.platform == "win32"


class CheckMetadataConsistencyInBackground(jsfile.PerClusterDataConsistencyHook):
    """Check the metadata consistency of a sharded cluster."""

    IS_BACKGROUND = True

    # The 'CheckMetadataConsistency' hook relies on the 'isMaster' command to asses if the fixture cluster is sharded.
    SKIP_TESTS = [
        # Skip tests that set a failPoint to make the 'isMaster' command unconditionally fail.
        "bazel-bin/install/bin/executor_integration_test",
        "bazel-bin/install/bin/rpc_integration_test",
        "bazel-bin/install/bin/asio_transport_integration_test",
        # Skip tests that update the internalDocumentSourceGroupMaxMemoryBytes parameter and make
        # checkMetadataConsistency fail with QueryExceededMemoryLimitNoDiskUseAllowed error.
        "jstests/aggregation/sources/unionWith/unionWith.js",
        "jstests/core/query/release_memory/group.js",
        "jstests/core/query/query_settings/query_settings_knob_validation_pbt.js",
        "jstests/core/query/query_knob_correctness_pbt.js",
        # Skip tests that enable the 'simulateAvailableDiskSpace' failpoint on all primaries, which
        # makes a concurrent checkMetadataConsistency aggregation fail with OutOfDiskSpace.
        "jstests/core/query/release_memory/graph_lookup.js",
        "jstests/core/query/release_memory/hash_lookup.js",
        "jstests/core/query/release_memory/hash_lookup_unwind.js",
        "jstests/core/query/release_memory/set_window_fields.js",
        "jstests/core/query/release_memory/sort.js",
        "jstests/core/query/release_memory/text_or.js",
        # Skip tests that directly create/drop system.buckets collections, bypassing the normal
        # timeseries creation path, which transiently produces malformed bucket collections.
        # TODO(SERVER-111600): Remove these exceptions
        "jstests/core/timeseries/ddl/timeseries_user_system_buckets.js",
        "jstests/core/timeseries/ddl/timeseries_drop_legacy.js",
        "jstests/core/timeseries/ddl/rename_timeseries_legacy.js",
        "jstests/core/timeseries/ddl/timeseries_clustered_index_options_legacy.js",
        # During commit of timeseries $out, CheckMetadataConsistency may see the committed
        # system.buckets collection, but its corresponding view has not yet been created.
        # TODO(SERVER-131165): Remove those exceptions once the false positive bug is fixed
        # TODO(SERVER-111600): Remove these exceptions once only viewless collections exist
        "jstests/core/timeseries/query/timeseries_out_non_sharded.js",
        "jstests/concurrency/fsm_workloads/query/timeseries/timeseries_agg_out.js",
    ]

    if _IS_WINDOWS:
        SKIP_TESTS = [testname_utils.denormalize_test_file(path)[1] for path in SKIP_TESTS]

    def __init__(self, hook_logger, fixture, shell_options=None):
        """Initialize CheckMetadataConsistencyInBackground."""

        if not isinstance(fixture, shardedcluster.ShardedClusterFixture) and not isinstance(
            fixture, multi_sharded_cluster.MultiShardedClusterFixture
        ):
            raise ValueError(
                f"'fixture' must be an instance of ShardedClusterFixture or MultiShardedClusterFixture, but got"
                f" {fixture.__class__.__name__}"
            )

        description = (
            "Perform consistency checks between the config database and metadata "
            "stored/cached in the shards"
        )
        js_filename = os.path.join("jstests", "hooks", "run_check_metadata_consistency.js")
        super().__init__(
            hook_logger, fixture, js_filename, description, shell_options=shell_options
        )

        self._background_job = None

    def before_suite(self, test_report):
        """Start the background thread."""

        self._background_job = _BackgroundJob("CheckMetadataConsistencyInBackground")
        self.logger.info("Starting background metadata consistency checker thread")
        self._background_job.start()

    def after_suite(self, test_report, teardown_flag=None):
        """Signal background metadata consistency checker thread to exit, and wait until it does."""

        if self._background_job is None:
            return

        self.logger.info("Stopping background metadata consistency checker thread")
        self._background_job.stop()

    def before_test(self, test, test_report):  # noqa: D205,D400
        """Instruct background metadata consistency checker thread to run while 'test' is also
        running.
        """

        if self._background_job is None:
            return

        # Keep the hook's TestData specific to the current test.
        shell_options = copy.deepcopy(self._shell_options or {})
        test_data = shell_options.setdefault("global_vars", {}).setdefault("TestData", {})
        # TODO SERVER-75675 do not skip index consistency check
        test_data["skipCheckingIndexesConsistentAcrossCluster"] = True
        test_data["allowCheckMetadataConsistencyLockBusy"] = test.test_name.endswith(
            ".js"
        ) and "can_exceed_ddl_lock_timeout" in jscomment.get_tags(test.test_name)

        hook_test_case = _ContinuousDynamicJSTestCase.create_before_test(
            test.logger, test, self, self._js_filename, shell_options
        )
        hook_test_case.configure(self.fixture)

        if test.test_name in self.SKIP_TESTS:
            self.logger.info(
                "Metadata consistency check explicitely disabled for %s", test.test_name
            )
            return

        self.logger.info("Resuming background metadata consistency checker thread")
        self._background_job.resume(hook_test_case, test_report)

    def after_test(self, test, test_report):  # noqa: D205,D400
        """Instruct background metadata consistency checker thread to stop running now that 'test'
        has finished running.
        """

        if self._background_job is None:
            return

        if test.test_name in self.SKIP_TESTS:
            return

        self.logger.info("Pausing background metadata consistency checker thread")
        self._background_job.pause()

        if self._background_job.exc_info is not None:
            if isinstance(self._background_job.exc_info[1], errors.TestFailure):
                # If the mongo shell process running the JavaScript file exited with a non-zero
                # return code, then we raise an errors.ServerFailure exception to cause resmoke.py's
                # test execution to stop.
                raise errors.ServerFailure(self._background_job.exc_info[1].args[0])
            else:
                self.logger.error(
                    "Encountered an error inside background metadata consistency checker thread",
                    exc_info=self._background_job.exc_info,
                )
                raise self._background_job.exc_info[1]
