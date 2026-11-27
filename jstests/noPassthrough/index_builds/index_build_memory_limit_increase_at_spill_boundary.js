/**
 * Tests that a running index build picks up an increased 'maxIndexBuildMemoryUsageMegabytes'
 * value after a spill boundary, without any restart in between: the build is paused mid-scan
 * while spilling under a low limit, the limit is raised with setParameter, and the live sorter
 * applies the new budget at its next spill. The effect is observed through the index build's
 * serverStatus spill metrics, not only through the log line that reports the refresh.
 */
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {IndexBuildTest} from "jstests/noPassthrough/libs/index_builds/index_build.js";
import {checkLog} from "src/mongo/shell/check_log.js";

describe("running index build with a raised memory limit", function () {
    // Byte-based limits beneath the minimum are only accepted at runtime, while testing
    // diagnostics are enabled, so the low limit is set with setParameter rather than at startup.
    const lowLimitMB = 10;
    const raisedLimitMB = 500;

    // Each indexed value is at least 1 MB, so the collection scan spills repeatedly under the
    // low limit.
    const numDocuments = 100;
    const hangBeforeDocument = 30;

    // A second pause once the raised budget has been in effect for a while, to observe how much
    // the sorter now holds in memory. The sorter measures its usage as memory pool capacity,
    // which runs to a few MB per 1 MB key, so this is placed where the keys accumulated since the
    // raise are far above the low limit yet still well within the raised per-index budget, even
    // with that budget split across two indexes. Pausing any later risks landing right after a
    // spill that emptied the sorter again.
    const hangAfterDocument = 60;

    const indexBulkBuilderStats = (conn) =>
        assert.commandWorked(conn.adminCommand({serverStatus: 1})).indexBulkBuilder;

    // Asserts, from serverStatus snapshots taken when the build started, when it was paused for
    // the raise, and when it finished, that the raise changed how the build spilled: it spilled
    // fewer times per scanned document after the raise than before it, even though more documents
    // were scanned after it.
    const assertSpillRateDropped = (statsAtStart, statsAtRaise, statsAtEnd) => {
        const spillsBeforeRaise = statsAtRaise.spilledRanges - statsAtStart.spilledRanges;
        const spillsAfterRaise = statsAtEnd.spilledRanges - statsAtRaise.spilledRanges;
        const docsBeforeRaise = hangBeforeDocument;
        const docsAfterRaise = numDocuments - hangBeforeDocument;
        jsTest.log.info("Spills before and after the raise", {
            spillsBeforeRaise,
            docsBeforeRaise,
            spillsAfterRaise,
            docsAfterRaise,
        });
        assert.gt(spillsBeforeRaise, 0, "expected the build to spill under the low limit", {
            statsAtStart,
            statsAtRaise,
        });
        // Under the low limit the remaining documents would have needed many more spills. After
        // the raise they largely fit in memory, leaving the spill that picks up the raise, the
        // final flush of the in-memory tail, and little else.
        assert.lt(
            spillsAfterRaise * docsBeforeRaise,
            spillsBeforeRaise * docsAfterRaise,
            "expected fewer spills per document after the raise",
            {spillsBeforeRaise, spillsAfterRaise, docsBeforeRaise, docsAfterRaise},
        );
    };

    // Asserts, while the build is paused late in the scan, that the sorter holds more than the low
    // limit in memory. Under the low limit it could never have accumulated this much before
    // spilling.
    const assertHoldsMoreThanLowLimit = (stats) => {
        jsTest.log.info("Sorter memory usage at the late pause", {memUsage: stats.memUsage});
        assert.gt(stats.memUsage, lowLimitMB * 1024 * 1024, "sorter still bound by the low limit", {
            stats,
        });
    };

    before(function () {
        this.rst = new ReplSetTest({nodes: 1});
        this.rst.startSet();
        this.rst.initiate();
        this.originalLimitMB = assert.commandWorked(
            this.rst.getPrimary().adminCommand({
                getParameter: 1,
                maxIndexBuildMemoryUsageMegabytes: 1,
            }),
        ).maxIndexBuildMemoryUsageMegabytes;
    });

    // Failpoints armed by a test case. They match on '_id' only, not on collection, so one left
    // armed by a failed case would hang the next build at the same document and turn an assertion
    // failure into a timeout.
    beforeEach(function () {
        this.armedFailPoints = [];
        this.armFailPoint = (conn, name, data) => {
            const fp = configureFailPoint(conn, name, data);
            this.armedFailPoints.push(fp);
            return fp;
        };
    });

    afterEach(function () {
        // Disarm in reverse order. Turning off an already-off failpoint is a no-op, so the explicit
        // off() calls in the test bodies stay for the normal path.
        for (const fp of this.armedFailPoints.reverse()) {
            fp.off();
        }
        // Don't leak the limit set by this case into the next one.
        assert.commandWorked(
            this.rst.getPrimary().adminCommand({
                setParameter: 1,
                maxIndexBuildMemoryUsageMegabytes: this.originalLimitMB,
            }),
        );
    });

    after(function () {
        this.rst.stopSet();
    });

    it("applies the raised limit at the next spill boundary of the same live sorter", function () {
        const rst = this.rst;
        const primary = rst.getPrimary();
        const coll = primary.getDB("test")[jsTestName()];
        const control = primary.getDB("test")[jsTestName() + "_control"];

        // The control collection holds the same documents and gets the same index built without
        // any limit change, to compare the resulting index contents against.
        const bulk = coll.initializeUnorderedBulkOp();
        const controlBulk = control.initializeUnorderedBulkOp();
        for (let i = 0; i < numDocuments; i++) {
            const doc = {_id: i, a: i.toString().repeat(1024 * 1024)};
            bulk.insert(doc);
            controlBulk.insert(doc);
        }
        assert.commandWorked(bulk.execute());
        assert.commandWorked(controlBulk.execute());

        assert.commandWorked(
            primary.adminCommand({setParameter: 1, maxIndexBuildMemoryUsageMegabytes: lowLimitMB}),
        );

        // Hang the build before inserting the keys of one document, after it has already spilled
        // several times under the low limit.
        const fp = this.armFailPoint(
            primary,
            "hangIndexBuildDuringCollectionScanPhaseBeforeInsertion",
            {fieldsToMatch: {_id: hangBeforeDocument}},
        );
        const fpLate = this.armFailPoint(
            primary,
            "hangIndexBuildDuringCollectionScanPhaseAfterInsertion",
            {fieldsToMatch: {_id: hangAfterDocument}},
        );

        const statsAtStart = indexBulkBuilderStats(primary);
        const awaitIndexBuild = IndexBuildTest.startIndexBuild(primary, coll.getFullName(), {a: 1});
        fp.wait();
        const statsAtRaise = indexBulkBuilderStats(primary);

        // Raise the limit while the build is hung. There is no restart: only a running build that
        // re-reads the limit at a spill boundary can pick this up.
        assert.commandWorked(
            primary.adminCommand({
                setParameter: 1,
                maxIndexBuildMemoryUsageMegabytes: raisedLimitMB,
            }),
        );
        fp.off();

        // By the late pause the sorter has picked up the raise and accumulated the keys of every
        // document since, far more than the low limit allowed.
        fpLate.wait();
        assertHoldsMoreThanLowLimit(indexBulkBuilderStats(primary));
        fpLate.off();

        awaitIndexBuild();
        IndexBuildTest.assertIndexes(coll, 2, ["_id_", "a_1"]);
        assertSpillRateDropped(statsAtStart, statsAtRaise, indexBulkBuilderStats(primary));

        // The remaining ~70 MB of keys are inserted after the raise. Still holding the low limit,
        // the sorter spills again within a few insertions, and that spill boundary is where the
        // raised per-index budget is picked up.
        checkLog.containsJson(primary, 13014900, {
            oldMaxMemoryUsageBytes: lowLimitMB * 1024 * 1024,
            newMaxMemoryUsageBytes: raisedLimitMB * 1024 * 1024,
        });

        // Correctness: the index built across the limit change holds exactly the right keys.
        const validation = coll.validate();
        assert(validation.valid, "index validation failed after build across limit change", {
            validation,
        });

        // And it produces the same key order as the control build that never saw the change. The
        // hinted scan streams documents one at a time, so the 1 MB values never accumulate.
        const awaitControlBuild = IndexBuildTest.startIndexBuild(primary, control.getFullName(), {
            a: 1,
        });
        awaitControlBuild();
        IndexBuildTest.assertIndexes(control, 2, ["_id_", "a_1"]);
        const indexOrderOf = (c) => {
            const order = [];
            c.find({}, {_id: 1})
                .sort({a: 1})
                .hint({a: 1})
                .forEach((d) => order.push(d._id));
            return order;
        };
        assert.eq(indexOrderOf(coll), indexOrderOf(control));
    });

    it("applies the raised limit split per index at each sorter's spill boundary", function () {
        const rst = this.rst;
        const primary = rst.getPrimary();
        const coll = primary.getDB("test")[jsTestName() + "_two_indexes"];

        const bulk = coll.initializeUnorderedBulkOp();
        for (let i = 0; i < numDocuments; i++) {
            bulk.insert({_id: i, a: i.toString().repeat(1024 * 1024), c: i});
        }
        assert.commandWorked(bulk.execute());

        assert.commandWorked(
            primary.adminCommand({setParameter: 1, maxIndexBuildMemoryUsageMegabytes: lowLimitMB}),
        );

        // Two indexes with ~1 MB keys each. The limit is split across the indexes, so each
        // sorter gets half.
        const numIndexes = 2;
        const fp = this.armFailPoint(
            primary,
            "hangIndexBuildDuringCollectionScanPhaseBeforeInsertion",
            {fieldsToMatch: {_id: hangBeforeDocument}},
        );
        const fpLate = this.armFailPoint(
            primary,
            "hangIndexBuildDuringCollectionScanPhaseAfterInsertion",
            {fieldsToMatch: {_id: hangAfterDocument}},
        );

        const statsAtStart = indexBulkBuilderStats(primary);
        const awaitIndexBuild = IndexBuildTest.startIndexBuild(primary, coll.getFullName(), [
            {a: 1},
            {a: 1, c: 1},
        ]);
        fp.wait();
        const statsAtRaise = indexBulkBuilderStats(primary);

        assert.commandWorked(
            primary.adminCommand({
                setParameter: 1,
                maxIndexBuildMemoryUsageMegabytes: raisedLimitMB,
            }),
        );
        fp.off();

        // The memory figure is the total across both sorters, each now holding far more than its
        // half of the low limit.
        fpLate.wait();
        assertHoldsMoreThanLowLimit(indexBulkBuilderStats(primary));
        fpLate.off();

        awaitIndexBuild();
        IndexBuildTest.assertIndexes(coll, 3, ["_id_", "a_1", "a_1_c_1"]);
        assertSpillRateDropped(statsAtStart, statsAtRaise, indexBulkBuilderStats(primary));

        // Each of the two sorters refreshed its own budget to half of the raised total at its own
        // spill boundary.
        checkLog.checkContainsWithAtLeastCountJson(
            primary,
            13014900,
            {
                oldMaxMemoryUsageBytes: (lowLimitMB / numIndexes) * 1024 * 1024,
                newMaxMemoryUsageBytes: (raisedLimitMB / numIndexes) * 1024 * 1024,
            },
            numIndexes,
        );

        // Both indexes hold exactly the right keys after building across the limit change.
        const validation = coll.validate();
        assert(validation.valid, "index validation failed after build across limit change", {
            validation,
        });
    });
});
