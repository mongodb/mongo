/**
 * Tests that the 'operationResponseMaxMS' server parameter interrupts lengthy oplog scans in change
 * stream queries, causing getMore requests to return partial results with advancing post-batch
 * resume tokens (PBRTs) before the oplog tail is reached.
 *
 * The test slows down the oplog scan with the 'hangCollScanDoWork' failpoint configured to sleep a
 * fixed amount on every CollectionScan::doWork() call. Because each doWork() is delayed, the scan
 * reads several oplog entries before the 'operationResponseMaxMS' deadline fires and interrupts it.
 * Each interrupted getMore returns an empty batch (the watched collection has no events) with a PBRT
 * that reflects the oplog position reached before the interruption.
 *
 * Delaying every doWork() call - rather than blocking a single, fixed call - is deliberate:
 * 'hangCollScanDoWork' is a global failpoint, so the number of doWork() calls that precede the first
 * post-resume oplog entry (cursor creation, oplog-visibility yields, and unrelated background
 * collection scans) is not deterministic. A per-call delay guarantees the scan advances past the
 * resume-boundary entry before the deadline fires, so the PBRT reliably advances.
 *
 * @tags: [
 *   requires_replication,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";

const kScanMaxMS = 1000;
const kNumDocs = 500;
const kDoWorkDelayMS = 50;

// The getMore blocks until the response deadline fires and then returns. Allow generous slack
// for slow machines (e.g. TSAN-instrumented builds); the important property is that it returns
// well before 'kGetMoreMaxTimeMS', which is the fallback when the deadline does not fire.
const kGetMoreMaxTimeMS = 30000;
const kMaxGetMoreDurationMS = kGetMoreMaxTimeMS / 2;

const rst = new ReplSetTest({
    nodes: 1,
    nodeOptions: {setParameter: {internalOperationResponseMaxMS: kScanMaxMS}},
});
rst.startSet();
rst.initiate();

const primary = rst.getPrimary();
const testDB = primary.getDB(jsTestName());

try {
    const watchedCollName = "watched";
    const unrelatedColl = testDB.getCollection("unrelated");

    // Create the watched collection before opening the change stream so the DDL oplog entry
    // is already behind the stream's start position.
    assert.commandWorked(testDB.createCollection(watchedCollName));

    // Use an explicit session so the change stream cursor and its getMores share one lsid.
    const session = primary.startSession();
    const sessionDB = session.getDatabase(jsTestName());

    // Open a change stream on the watched collection. Use batchSize:0 so the initial
    // response contains no documents; the cursor's postBatchResumeToken reflects the current
    // oplog tail.
    const aggRes = assert.commandWorked(
        sessionDB.runCommand({
            aggregate: watchedCollName,
            pipeline: [{$changeStream: {}}],
            cursor: {batchSize: 0},
        }),
    );

    const initialPBRT = aggRes.cursor.postBatchResumeToken;
    assert(initialPBRT, "Expected initial PBRT in aggregate response");

    let cursorId = aggRes.cursor.id;
    assert.neq(NumberLong(0), cursorId, "Expected an open change stream cursor");

    // Insert documents into an unrelated collection. These generate oplog entries with a
    // namespace that does not match the watched collection. Each getMore will scan these
    // entries, find no matching change events, and - when interrupted by the timeout -
    // return an empty batch whose PBRT has advanced past the last scanned entry.
    assert.commandWorked(
        unrelatedColl.insertMany(Array.from({length: kNumDocs}, (_, i) => ({_id: i}))),
    );

    // Runs a getMore whose oplog scan is slowed by delaying every CollectionScan::doWork()
    // call by 'kDoWorkDelayMS'. The accumulated delay drives the scan past 'kScanMaxMS', so the
    // 'operationResponseMaxMS' deadline interrupts it after it has read several oplog entries,
    // and the getMore returns an empty batch with an advanced PBRT. The getMore self-interrupts
    // once the deadline is reached, so it can be issued inline without a background thread.
    const runSlowGetMore = (cId) => {
        const fp = configureFailPoint(primary, "hangCollScanDoWork", {delay: kDoWorkDelayMS});
        const start = Date.now();
        try {
            return assert.commandWorked(
                sessionDB.runCommand({
                    getMore: cId,
                    collection: watchedCollName,
                    maxTimeMS: kGetMoreMaxTimeMS,
                }),
            );
        } finally {
            fp.off();
            // The 'internalOperationResponseMaxMS' deadline must fire even while the scan is
            // waiting for new oplog entries, so the getMore returns close to the configured
            // deadline instead of blocking until 'kGetMoreMaxTimeMS'.
            assert.lt(
                Date.now() - start,
                kMaxGetMoreDurationMS,
                "getMore must return shortly after the configured response deadline",
            );
        }
    };

    // First getMore: the scan is interrupted after reading several oplog entries from
    // unrelatedColl. The batch is empty (no matching events), but the PBRT has advanced.
    const res1 = runSlowGetMore(cursorId);

    assert.eq(
        0,
        res1.cursor.nextBatch.length,
        "Expected empty batch: watched collection has no change events",
    );

    const pbrt1 = res1.cursor.postBatchResumeToken;
    assert(pbrt1, "Expected PBRT in first getMore response");
    assert.gt(
        bsonWoCompare(pbrt1, initialPBRT),
        0,
        "PBRT must advance after a partial oplog scan",
    );

    assert.eq(
        res1.cursor.id,
        cursorId,
        "Cursor must remain open after a timeout-interrupted scan",
    );

    // Insert a second batch so the second getMore continues to have unscanned oplog entries
    // past the position where the first getMore was interrupted.
    assert.commandWorked(
        unrelatedColl.insertMany(Array.from({length: kNumDocs}, (_, i) => ({_id: kNumDocs + i}))),
    );

    // Second getMore: the scan resumes from where it was interrupted, reads further oplog
    // entries from unrelatedColl, and is interrupted again. The PBRT advances further.
    const res2 = runSlowGetMore(cursorId);

    assert.eq(0, res2.cursor.nextBatch.length, "Expected empty batch from second partial scan");

    const pbrt2 = res2.cursor.postBatchResumeToken;
    assert(pbrt2, "Expected PBRT in second getMore response");
    assert.gt(
        bsonWoCompare(pbrt2, pbrt1),
        0,
        "PBRT must advance further in second partial scan",
    );

    assert.eq(
        cursorId,
        res2.cursor.id,
        "Cursor must remain open after second timeout-interrupted scan",
    );

    // Selective downstream filter: the watched collection has events that pass the change stream's
    // oplog filter (so the cursor produces a non-empty batch), but a downstream $match rejects every
    // event. Once the deadline fires, the cursor must not keep scanning just because the rejected
    // batch left it with no results to return.
    {
        const filteredCollName = "watchedFiltered";
        assert.commandWorked(testDB.createCollection(filteredCollName));

        const filteredSession = primary.startSession();
        const filteredSessionDB = filteredSession.getDatabase(jsTestName());

        // Disable periodic yielding before the filtered change stream is opened. The yield policy
        // captures 'internalQueryExecYieldPeriodMS' when the executor is constructed (at aggregate
        // time), so setting it afterwards would have no effect on this cursor. With periodic
        // yielding disabled, the response deadline can only be observed at the batch boundary.
        const previousYieldPeriodMS =
            primary.adminCommand({getParameter: 1, internalQueryExecYieldPeriodMS: 1})
                .internalQueryExecYieldPeriodMS;
        assert.commandWorked(
            primary.adminCommand({setParameter: 1, internalQueryExecYieldPeriodMS: 100000}),
        );
        try {
            const filteredAggRes = assert.commandWorked(
                filteredSessionDB.runCommand({
                    aggregate: filteredCollName,
                    // Use the equivalent regex rather than an equality predicate: the change stream
                    // rewrite pushes 'operationType: "delete"' into the oplog filter as 'op: "d"',
                    // which would filter out the inserted events before they could fill the cursor's
                    // batches. A regex cannot be rewritten, so the events reach this $match and are
                    // rejected downstream, which is the behavior this case exercises.
                    pipeline: [
                        {$changeStream: {}},
                        {$match: {operationType: {$regex: "^delete$"}}},
                    ],
                    cursor: {batchSize: 0},
                }),
            );

            const filteredCursorId = filteredAggRes.cursor.id;
            assert.neq(NumberLong(0), filteredCursorId, "Expected an open change stream cursor");

            // Insert a backlog of events that pass the oplog filter but are rejected downstream.
            const filteredColl = testDB.getCollection(filteredCollName);
            assert.commandWorked(
                filteredColl.insertMany(Array.from({length: kNumDocs}, (_, i) => ({_id: i}))),
            );

            // Slow the scan so it runs past the response deadline.
            const fp = configureFailPoint(primary, "hangCollScanDoWork", {delay: kDoWorkDelayMS});
            const filteredStart = Date.now();
            let filteredRes;
            try {
                filteredRes = assert.commandWorked(
                    filteredSessionDB.runCommand({
                        getMore: filteredCursorId,
                        collection: filteredCollName,
                        maxTimeMS: kGetMoreMaxTimeMS,
                    }),
                );
            } finally {
                fp.off();
            }
            const filteredElapsed = Date.now() - filteredStart;

            assert.eq(
                0,
                filteredRes.cursor.nextBatch.length,
                "Expected empty batch: all events rejected downstream",
            );
            assert.lt(
                filteredElapsed,
                kMaxGetMoreDurationMS,
                "getMore must return near the response deadline even when a downstream filter rejects the batch",
            );

            assert.commandWorked(
                filteredSessionDB.runCommand({
                    killCursors: filteredCollName,
                    cursors: [filteredCursorId],
                }),
            );
        } finally {
            assert.commandWorked(
                primary.adminCommand({
                    setParameter: 1,
                    internalQueryExecYieldPeriodMS: previousYieldPeriodMS,
                }),
            );
            filteredSession.endSession();
        }
    }

    // Clean up the change stream cursor and session.
    assert.commandWorked(sessionDB.runCommand({killCursors: watchedCollName, cursors: [cursorId]}));
    session.endSession();
} finally {
    rst.stopSet();
}
