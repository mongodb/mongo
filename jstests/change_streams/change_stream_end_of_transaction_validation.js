/**
 * Tests the end-of-transaction validation performed by the ChangeStreamTest fixture and by the
 * assertNoEventsAfterEndOfTransaction() helper.
 *
 * @tags: [
 *   requires_fcv_90,
 *   uses_change_streams,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {
    pipelinePreservesCommitTimestampMetadata,
    pipelinePreservesEndOfTransactionMetadata,
    assertChangeStreamEventEq,
    assertNoEventsAfterEndOfTransaction,
    itWhenEndOfTransactionIsUsable,
    verifyTransactionCommitTimestamps,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("assertNoEventsAfterEndOfTransaction", function () {
    const lsid = {id: UUID()};

    const insert = (txnNumber) => ({operationType: "insert", lsid, txnNumber});
    const endOfTransaction = (txnNumber) => ({
        operationType: "endOfTransaction",
        lsid,
        txnNumber,
    });

    it("accepts a transaction whose endOfTransaction event is last", function () {
        assertNoEventsAfterEndOfTransaction([
            insert(NumberLong(1)),
            endOfTransaction(NumberLong(1)),
        ]);
    });

    it("rejects an event after the endOfTransaction event", function () {
        assert.throws(() =>
            assertNoEventsAfterEndOfTransaction([
                insert(NumberLong(1)),
                endOfTransaction(NumberLong(1)),
                insert(NumberLong(1)),
            ]),
        );
    });

    it("rejects a second endOfTransaction event for the same transaction", function () {
        assert.throws(() =>
            assertNoEventsAfterEndOfTransaction([
                insert(NumberLong(1)),
                endOfTransaction(NumberLong(1)),
                endOfTransaction(NumberLong(1)),
            ]),
        );
    });

    it("accepts distinct transactions", function () {
        assertNoEventsAfterEndOfTransaction([
            insert(NumberLong(1)),
            endOfTransaction(NumberLong(1)),
            insert(NumberLong(2)),
            endOfTransaction(NumberLong(2)),
        ]);
    });
});

describe("pipelinePreservesEndOfTransactionMetadata", function () {
    const changeStreamStage = {$changeStream: {showEndOfTransaction: "required"}};

    it("accepts a change stream pipeline whose later stages preserve metadata fields", function () {
        assert(
            pipelinePreservesEndOfTransactionMetadata([
                changeStreamStage,
                {$match: {"fullDocument._id": 1}},
                {$addFields: {extra: 1}},
            ]),
        );
    });

    it("rejects a pipeline whose first stage is not a $changeStream stage", function () {
        assert(
            !pipelinePreservesEndOfTransactionMetadata([
                {$match: {"fullDocument._id": 1}},
                {$addFields: {extra: 1}},
            ]),
        );
    });

    it("rejects a pipeline whose later stage rewrites a metadata field", function () {
        assert(!pipelinePreservesEndOfTransactionMetadata([changeStreamStage, {$unset: "lsid"}]));
    });

    it("rejects a pipeline that drops the session-identifying 'lsid.id' subfield", function () {
        assert(
            !pipelinePreservesEndOfTransactionMetadata([changeStreamStage, {$unset: "lsid.id"}]),
        );
        assert(
            !pipelinePreservesEndOfTransactionMetadata([
                changeStreamStage,
                {$project: {"lsid.id": 0}},
            ]),
        );
    });

    it("accepts a pipeline that drops only the non-identifying 'lsid.uid' subfield", function () {
        assert(
            pipelinePreservesEndOfTransactionMetadata([changeStreamStage, {$unset: "lsid.uid"}]),
        );
        assert(
            pipelinePreservesEndOfTransactionMetadata([
                changeStreamStage,
                {$project: {"lsid.uid": 0}},
            ]),
        );
    });

    it("does not require the commit-timestamp field, which the ordering check does not use", function () {
        assert(
            pipelinePreservesEndOfTransactionMetadata([
                changeStreamStage,
                {$unset: "commitTimestamp"},
            ]),
        );
    });
});

describe("pipelinePreservesCommitTimestampMetadata", function () {
    const changeStreamStage = {
        $changeStream: {showEndOfTransaction: "required", showCommitTimestamp: true},
    };

    it("accepts pipelines that preserve the commit-timestamp fields", function () {
        assert(
            pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$match: {"fullDocument._id": 1}},
            ]),
        );
        assert(
            pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$project: {lsid: 1, txnNumber: 1, commitTimestamp: 1}},
            ]),
        );
        assert(
            pipelinePreservesCommitTimestampMetadata([changeStreamStage, {$addFields: {extra: 1}}]),
        );
    });

    it("rejects a pipeline whose later stage drops or rewrites a commit-timestamp field", function () {
        assert(
            !pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$unset: "commitTimestamp"},
            ]),
        );
        // Dropping the transaction identity prevents the events from being keyed by transaction.
        assert(
            !pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$project: {commitTimestamp: 1}},
            ]),
        );
        assert(
            !pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$project: {operationType: 1}},
            ]),
        );
        assert(
            !pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$set: {commitTimestamp: 1}},
            ]),
        );
    });

    it("rejects a pipeline that drops the session-identifying 'lsid.id' subfield", function () {
        assert(!pipelinePreservesCommitTimestampMetadata([changeStreamStage, {$unset: "lsid.id"}]));
        assert(
            !pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$project: {"lsid.id": 0}},
            ]),
        );
    });

    it("accepts a pipeline that drops only the non-identifying 'lsid.uid' subfield", function () {
        assert(pipelinePreservesCommitTimestampMetadata([changeStreamStage, {$unset: "lsid.uid"}]));
        assert(
            pipelinePreservesCommitTimestampMetadata([
                changeStreamStage,
                {$project: {"lsid.uid": 0}},
            ]),
        );
    });

    it("rejects a pipeline whose first stage is not a $changeStream stage", function () {
        assert(!pipelinePreservesCommitTimestampMetadata([{$match: {"fullDocument._id": 1}}]));
    });
});

describe("verifyTransactionCommitTimestamps", function () {
    const lsid = {id: UUID()};
    const otherLsid = {id: UUID()};
    const ts1 = Timestamp(1, 1);
    const ts2 = Timestamp(2, 2);

    const event = (txnNumber, commitTimestamp, eventLsid = lsid) => {
        const e = {operationType: "insert", lsid: eventLsid, txnNumber};
        if (commitTimestamp !== undefined) {
            e.commitTimestamp = commitTimestamp;
        }
        return e;
    };

    it("records the first commitTimestamp and accepts later events that match", function () {
        verifyTransactionCommitTimestamps(
            [event(NumberLong(1), ts1), event(NumberLong(1), ts1)],
            new Map(),
        );
    });

    it("accepts transactions whose events never carry a commitTimestamp", function () {
        verifyTransactionCommitTimestamps([event(NumberLong(1)), event(NumberLong(1))], new Map());
    });

    it("rejects a later event with a different commitTimestamp", function () {
        assert.throws(() =>
            verifyTransactionCommitTimestamps(
                [event(NumberLong(1), ts1), event(NumberLong(1), ts2)],
                new Map(),
            ),
        );
    });

    it("rejects a later event missing the commitTimestamp seen on the first event", function () {
        assert.throws(() =>
            verifyTransactionCommitTimestamps(
                [event(NumberLong(1), ts1), event(NumberLong(1))],
                new Map(),
            ),
        );
    });

    it("rejects a commitTimestamp that appears only on a later event", function () {
        assert.throws(() =>
            verifyTransactionCommitTimestamps(
                [event(NumberLong(1)), event(NumberLong(1), ts1)],
                new Map(),
            ),
        );
    });

    it("rejects a commitTimestamp that appears only on a later batch", function () {
        const commitTimestamps = new Map();
        verifyTransactionCommitTimestamps([event(NumberLong(1))], commitTimestamps);
        assert.throws(() =>
            verifyTransactionCommitTimestamps([event(NumberLong(1), ts1)], commitTimestamps),
        );
    });

    it("rejects a commitTimestamp that disappears in a later batch", function () {
        const commitTimestamps = new Map();
        verifyTransactionCommitTimestamps([event(NumberLong(1), ts1)], commitTimestamps);
        assert.throws(() =>
            verifyTransactionCommitTimestamps([event(NumberLong(1))], commitTimestamps),
        );
    });

    it("tracks commitTimestamps independently per transaction", function () {
        const commitTimestamps = new Map();
        verifyTransactionCommitTimestamps(
            [
                event(NumberLong(1), ts1),
                event(NumberLong(2), ts2, otherLsid),
                event(NumberLong(1), ts1),
                event(NumberLong(2), ts2, otherLsid),
            ],
            commitTimestamps,
        );
        assert.eq(ts1, commitTimestamps.get(tojsononeline({lsid, txnNumber: NumberLong(1)})));
        assert.eq(
            ts2,
            commitTimestamps.get(tojsononeline({lsid: otherLsid, txnNumber: NumberLong(2)})),
        );
    });

    it("ignores non-transactional events", function () {
        const commitTimestamps = new Map();
        verifyTransactionCommitTimestamps(
            [{operationType: "insert", commitTimestamp: ts1}, {operationType: "invalidate"}],
            commitTimestamps,
        );
        assert.eq(0, commitTimestamps.size);
    });
});

describe("ChangeStreamTest end-of-transaction validation with transforming pipelines", function () {
    const collName = jsTestName();

    before(function () {
        assertDropAndRecreateCollection(db, collName);
    });

    after(function () {
        assertDropCollection(db, collName);
    });

    // Unsetting a single metadata field leaves its sibling ('txnNumber') in place. Without the
    // pipeline-preservation gate, the fixture's lsid/txnNumber consistency check would fire on the
    // first transactional event and fail the test.
    itWhenEndOfTransactionIsUsable(
        db,
        "does not validate events whose pipeline removes 'lsid'",
        function () {
            runWithParamsAllNonConfigNodes(db, {allowEndOfTransaction: true}, () => {
                withChangeStreamTest(db, (cst) => {
                    const cursor = cst.startWatchingChanges({
                        pipeline: [
                            {$changeStream: {showEndOfTransaction: "required"}},
                            {$unset: "lsid"},
                        ],
                        collection: collName,
                    });

                    assert.commandWorked(db.getCollection(collName).insert({_id: 1}));

                    const changes = cst.getNextChanges(cursor, 1);
                    assertChangeStreamEventEq(changes[0], {
                        operationType: "insert",
                        ns: {db: db.getName(), coll: collName},
                        documentKey: {_id: 1},
                        fullDocument: {_id: 1},
                    });
                });
            });
        },
    );
});
