/**
 * This test checks that the ReplicatedFastCountManager isRunning gauges reported in server status
 * reflect the lifecycle of the flusher and tailer threads across step up and step down.
 *
 * All metrics are reported via the OTel server status integration.
 *
 * @tags: [
 *   featureFlagReplicatedFastCount,
 *   requires_replication,
 * ]
 */

import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

// Maximum amount of time that can elapse in an assert.soon() in this test before timeout. The
// default value is 10 minutes, but server status updates should never take that long.
const kServerStatusAssertTimeoutMs = 10_000; // 10 sec

/**
 * Returns the replicatedFastCount server status metrics subtree.
 */
function getMetrics(db) {
    return db.serverStatus().metrics?.replicatedFastCount ?? {};
}

describe("is running", function () {
    beforeEach(function () {
        this.rst = new ReplSetTest({nodes: 1});
        this.rst.startSet();
        this.db = this.rst.nodes[0].getDB("test");
    });

    it("before step up", function () {
        // The isRunning metrics are not yet set, so the OTel gauges have not been written and the
        // keys may be absent. Either absent or 0 is correct here.
        const metrics = getMetrics(this.db);
        assert.neq(metrics.flusher.isRunning, 1, metrics);
        assert.neq(metrics.tailer.isRunning, 1, metrics);
    });

    it("after step up", function () {
        this.rst.initiate();
        const metrics = getMetrics(this.db);
        assert.eq(metrics.tailer.isRunning, 1, metrics);
        assert.eq(metrics.flusher.isRunning, 1, metrics);
    });

    it("after step down", function () {
        // TODO(SERVER-124385): Enable once graceful stepdown is supported.
        if (TestData.doesNotSupportGracefulPlannedStepdown) {
            return;
        }
        this.rst.initiate();

        // Step down the primary to trigger ReplicatedFastCountManager shutdown.
        this.db.adminCommand({replSetStepDown: 60, force: true});

        assert.soon(
            () => {
                const metrics = getMetrics(this.db);
                return metrics.flusher.isRunning != 1 && metrics.tailer.isRunning != 1;
            },
            () =>
                `Expected isRunning metrics to not be 1 after stepdown, got ${tojson(getMetrics(this.db))}`,
            kServerStatusAssertTimeoutMs,
        );
    });

    afterEach(function () {
        this.rst.stopSet();
    });
});
