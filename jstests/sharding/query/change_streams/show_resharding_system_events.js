/**
 * Tests the behavior of change streams on a system.resharding.* namespace in the presence of
 * 'showSystemEvents' flag. This is a separate test from 'show_system_events.js' because it can only
 * operate in a sharded cluster.
 *
 * @tags: [
 *  requires_sharding,
 *  requires_fcv_90,
 *  uses_change_streams,
 *  change_stream_does_not_expect_txns,
 *  assumes_unsharded_collection,
 *  assumes_read_preference_unchanged,
 *  assumes_stable_shard_list,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {
    assertChangeStreamEventEq,
    isEndOfTransactionUsable,
} from "jstests/libs/query/change_stream_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {makeTempReshardingCollName} from "jstests/sharding/libs/reshard_collection_util.js";

const dbName = jsTestName();
const collName = jsTestName();

let st;
let testDB;
let testColl;
let endOfTransactionUsable;
let startPoint;

// Helper function to retrieve the UUID of the specified collection.
function getCollectionUuid(coll) {
    const collInfo = testDB.getCollectionInfos({name: coll.getName()})[0];
    return collInfo.info.uuid;
}

// Helper to confirm the sequence of events observed in the change stream.
function assertChangeStreamEventSequence(csConfig, expectedEvents) {
    // A 'required' stream needs the parameter enabled from open through the last getMore.
    const check = () => {
        // Open a change stream on the test DB using the given configuration.
        const finalConfig = Object.assign(
            {resumeAfter: startPoint, showExpandedEvents: true},
            endOfTransactionUsable ? {showEndOfTransaction: "required"} : {},
            csConfig,
        );
        const csCursor = testDB.watch([], finalConfig);

        // Confirm that we see the expected sequence of events.
        expectedEvents.forEach((expectedEvent) => {
            assert.soon(() => csCursor.hasNext());
            assertChangeStreamEventEq(csCursor.next(), expectedEvent);
        });
    };
    if (endOfTransactionUsable) {
        runWithParamsAllNonConfigNodes(testDB, {allowEndOfTransaction: true}, check);
    } else {
        check();
    }
}

describe("change streams on resharding system events with showSystemEvents", function () {
    let expectedReshardingEvents;

    before(function () {
        // Create a single-shard cluster for this test.
        st = new ShardingTest({
            shards: 1,
            rs: {
                nodes: 1,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {
                configOptions: {
                    setParameter: {
                        reshardingCriticalSectionTimeoutMillis: 24 * 60 * 60 * 1000,
                        writePeriodicNoops: true,
                        periodicNoopIntervalSecs: 1,
                    },
                },
            },
        });

        testDB = st.s.getDB(dbName);
        testColl = testDB[collName];

        endOfTransactionUsable = isEndOfTransactionUsable(st.s.getDB("admin"));

        // Shard the collection based on '_id'.
        st.shardColl(testColl, {_id: 1}, false);

        // Build an index on the collection to support the resharding operation.
        assert.commandWorked(testColl.createIndex({a: 1}));

        // Insert some documents that will be resharded.
        assert.commandWorked(testColl.insert({_id: 0, a: 0}));
        assert.commandWorked(testColl.insert({_id: 1, a: 1}));

        // Obtain a resume token indicating the start point for the test.
        startPoint = testDB.watch().getResumeToken();

        // Get the UUID of the collection before resharding.
        const oldUUID = getCollectionUuid(testColl);

        function reshard() {
            // Reshard the collection.
            assert.commandWorked(
                st.s.adminCommand({
                    reshardCollection: testColl.getFullName(),
                    key: {a: 1},
                    numInitialChunks: 1,
                }),
            );
        }

        // The resharding internal transaction must carry the 'allowEndOfTransaction' marker so that
        // the streams (opted in below) observe its 'endOfTransaction' event.
        if (endOfTransactionUsable) {
            runWithParamsAllNonConfigNodes(
                st.s.getDB("admin"),
                {allowEndOfTransaction: true},
                reshard,
            );
        } else {
            reshard();
        }

        // Get the UUID of the collection after resharding.
        const newUUID = getCollectionUuid(testColl);

        // Write one more sentinel document into the collection.
        assert.commandWorked(testColl.insert({_id: 2, a: 2}));

        // Now confirm the sequence of events that we expect to see in the change stream.
        const oldUUIDString = oldUUID.toString().match(/\"([^\"]+)\"/)[1];
        const reshardingCollName = makeTempReshardingCollName(
            st.s,
            testDB.getName(),
            testColl.getName(),
            oldUUIDString,
        );
        const reshardingNs = {
            db: testDB.getName(),
            coll: reshardingCollName,
        };
        const origNs = {
            db: testDB.getName(),
            coll: testColl.getName(),
        };

        expectedReshardingEvents = [
            {ns: reshardingNs, collectionUUID: newUUID, operationType: "create"},
            {
                ns: reshardingNs,
                collectionUUID: newUUID,
                operationType: "shardCollection",
                operationDescription: {shardKey: {a: 1}},
            },
            {
                ns: reshardingNs,
                collectionUUID: newUUID,
                operationType: "insert",
                fullDocument: {_id: 0, a: 0},
                documentKey: {a: 0, _id: 0},
            },
            {
                ns: reshardingNs,
                collectionUUID: newUUID,
                operationType: "insert",
                fullDocument: {_id: 1, a: 1},
                documentKey: {a: 1, _id: 1},
            },
            {
                operationType: "endOfTransaction",
            },
            {
                ns: reshardingNs,
                collectionUUID: newUUID,
                operationType: "startIndexBuild",
                operationDescription: {indexes: [{v: 2, key: {a: 1}, name: "a_1"}]},
            },
            {
                ns: reshardingNs,
                collectionUUID: newUUID,
                operationType: "createIndexes",
                operationDescription: {indexes: [{v: 2, key: {a: 1}, name: "a_1"}]},
            },
            {
                ns: origNs,
                collectionUUID: oldUUID,
                reshardingUUID: newUUID,
                operationType: "reshardBlockingWrites",
                operationDescription: {reshardingUUID: newUUID, type: "reshardFinalOp"},
            },
            {
                ns: origNs,
                collectionUUID: oldUUID,
                operationType: "reshardCollection",
                operationDescription: {
                    reshardUUID: newUUID,
                    shardKey: {a: 1},
                    oldShardKey: {_id: 1},
                    unique: false,
                    numInitialChunks: NumberLong(1),
                    provenance: "reshardCollection",
                },
            },
            {
                ns: origNs,
                collectionUUID: newUUID,
                operationType: "insert",
                fullDocument: {_id: 2, a: 2},
                documentKey: {a: 2, _id: 2},
            },
        ];
        if (!endOfTransactionUsable) {
            expectedReshardingEvents = expectedReshardingEvents.filter(
                (event) => event.operationType !== "endOfTransaction",
            );
        }
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    it("shows the full resharding event sequence when showSystemEvents is true", function () {
        assertChangeStreamEventSequence({showSystemEvents: true}, expectedReshardingEvents);
    });

    it("hides system events when showSystemEvents is false", function () {
        // With showSystemEvents set to false, we expect to only see events on the original
        // namespace and not see the "reshardBlockingWrites" event.
        const nonSystemEvents = expectedReshardingEvents.filter(
            (event) =>
                event.ns &&
                event.ns.coll === testColl.getName() &&
                event.operationType != "reshardBlockingWrites",
        );
        assertChangeStreamEventSequence({showSystemEvents: false}, nonSystemEvents);
    });
});
