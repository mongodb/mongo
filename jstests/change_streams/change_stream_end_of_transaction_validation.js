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
    pipelinePreservesEndOfTransactionMetadata,
    assertChangeStreamEventEq,
    assertNoEventsAfterEndOfTransaction,
    itWhenEndOfTransactionIsUsable,
    withChangeStreamTest,
} from "jstests/libs/query/change_stream_util.js";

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
        },
    );
});
