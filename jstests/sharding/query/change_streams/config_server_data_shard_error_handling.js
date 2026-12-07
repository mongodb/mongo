/**
 * Tests the behavior of change streams error handling.
 *
 * @tags: [
 *  # The test already runs db/cluster-scoped streams natively, so passthrough is redundant, and
 *  # it breaks the collection-scoped stream's event assertions once upconverted.
 *  do_not_run_in_whole_db_passthrough,
 *  do_not_run_in_whole_cluster_passthrough,
 *  requires_sharding,
 *  requires_fcv_83,
 *  requires_fcv_90,
 *  requires_persistence,
 *  # The test explicitly asserts EOT events.
 *  uses_end_of_transaction_events,
 *  assumes_stable_shard_list,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    ChangeStreamTest,
    isEndOfTransactionUsable,
    isResumableChangeStreamError,
    waitForClusterTime,
} from "jstests/libs/query/change_stream_util.js";
import {setParametersOnAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";
import {assertDropCollection} from "jstests/libs/collection_drop_recreate.js";

// Simplify the comparison for the events received. Match only the fields present in expected.
function filterToExpectedKeys(event, expected) {
    const filteredEvent = {};
    for (const key in expected) {
        if (event.hasOwnProperty(key)) {
            filteredEvent[key] = event[key];
        }
    }
    return filteredEvent;
}

// Verify the set of events generated for the changestream.
function verifyEvents({
    changeStream,
    cursor,
    isCollectionChangeStream = false,
    endOfTransactionChangeEvent = false,
}) {
    let expectedOperationTypes = [
        "create",
        "shardCollection",
        "createIndexes",
        "insert",
        "insert",
        "create",
        "shardCollection",
        "insert",
        "insert",
        "endOfTransaction",
        "startIndexBuild",
        "createIndexes",
        "reshardBlockingWrites",
        "reshardCollection",
    ];

    if (isCollectionChangeStream || !endOfTransactionChangeEvent) {
        expectedOperationTypes = expectedOperationTypes.filter(
            (event) => event !== "endOfTransaction",
        );

        if (isCollectionChangeStream) {
            const startIndex = 5;
            const nElements = 6;
            // For collection events we receive only: [create, shardCollection, createIndexes, insert, insert, reshardBlockingWrites, reshardCollection].
            expectedOperationTypes.splice(startIndex, nElements);
        }
    }

    const expectedChanges = expectedOperationTypes.map((opType) => {
        return {operationType: opType};
    });

    changeStream.assertNextChangesEqual({
        cursor: cursor,
        expectedChanges: expectedChanges,
    });
}

// Kills all shards and verifies that we throw an error associated to the cs cursor.
function killShardAndTestErrorForChangeStream({
    sharding,
    changeStream,
    cursor,
    endOfTransactionUsable,
}) {
    // Skip the data-consistency checks and collection validation before shutdown, as we are about
    // to kill the shards anyway; 'forRestart' avoids cleaning up the dbpaths we restart from.
    sharding.stopAllShards({skipCheckDBHashes: true, skipValidation: true}, true);

    let infoMessage = "";
    assert.soon(() => {
        try {
            // Attempt to read from the cursor, if the shard has been killed an exception will be thrown.
            changeStream.getNextBatch(cursor);
            infoMessage = "Unexpected. Change stream should have no events left to process.";
            return false;
        } catch (e) {
            // Log the error message received, which should state that the cursor cannot be read.
            jsTest.log.info("Cursor threw an error", {exception: e});
            // Most importantly verify that the error is resumable.
            return isResumableChangeStreamError(e);
        }
    }, "Test Failed: " + infoMessage);

    sharding.restartAllShards();

    // Restarted shards come back with the parameter's default value. Re-enable it explicitly so
    // streams opened by later cases are not disabled by a restart.
    if (endOfTransactionUsable) {
        setParametersOnAllNonConfigNodes(sharding.s.getDB("admin").getMongo(), {
            allowEndOfTransaction: true,
        });
    }
}

function createChangeStream({
    db,
    coll,
    allCluster = false,
    endOfTransactionUsable = false,
    startAtOperationTime,
}) {
    const cst = new ChangeStreamTest(db, {eventModifier: filterToExpectedKeys});
    const cursor = cst.startWatchingChanges({
        pipeline: [
            {
                $changeStream: {
                    showExpandedEvents: true,
                    showSystemEvents: true,
                    allChangesForCluster: allCluster,
                    ...(startAtOperationTime ? {startAtOperationTime} : {}),
                    ...(endOfTransactionUsable ? {showEndOfTransaction: "required"} : {}),
                },
            },
        ],
        collection: coll,
    });
    return [cst, cursor];
}

describe("change stream event sequence and error handling", function () {
    let st;
    let adminDB;
    let testDB;
    let testColl;
    let endOfTransactionUsable;
    let startAtOperationTime;

    before(function () {
        // Create a single-shard cluster for this test.
        st = new ShardingTest({
            shards: 1,
            rs: {
                nodes: 3,
                setParameter: {
                    writePeriodicNoops: true,
                    periodicNoopIntervalSecs: 1,
                },
            },
            other: {
                // Advance the config server's oplog too, since a whole-cluster stream opens a
                // cursor on it.
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });

        adminDB = st.s.getDB("admin");
        testDB = st.s.getDB(jsTestName());
        testColl = testDB[jsTestName()];

        endOfTransactionUsable = isEndOfTransactionUsable(adminDB);

        assertDropCollection(testDB, testColl.getName());

        // Record a timestamp before the events below are generated. Each scope opens its own
        // change stream from this timestamp in the corresponding 'it' block.
        startAtOperationTime = waitForClusterTime(adminDB, st);

        // Generate the events that all three scopes observe.
        function setupCollection() {
            //Setup sharding using _id.
            st.shardColl(testColl, {_id: 1}, false);

            // Build an index and insert some documents.
            assert.commandWorked(testColl.createIndex({a: 1}));
            assert.commandWorked(testColl.insert({_id: 0, a: 0}));
            assert.commandWorked(testColl.insert({_id: 1, a: 1}));

            // Reshard the collection.
            assert.commandWorked(
                st.s.adminCommand({
                    reshardCollection: testColl.getFullName(),
                    key: {a: 1},
                    numInitialChunks: 1,
                }),
            );
        }

        // The resharding internal transaction must carry the 'allowEndOfTransaction' marker so
        // that the streams (opted in below) observe its 'endOfTransaction' event. Keep the
        // parameter enabled for the whole test: the streams are opened with
        // 'showEndOfTransaction: required', which fails on getMore if the parameter is disabled.
        if (endOfTransactionUsable) {
            setParametersOnAllNonConfigNodes(adminDB.getMongo(), {allowEndOfTransaction: true});
        }

        setupCollection();
    });

    after(function () {
        if (st) {
            st.stop();
        }
    });

    // Opens a change stream on the given scope, verifies that it emits the expected resharding
    // events, then kills the shards and verifies that reading the stream reports a resumable error.
    function runScopeChecks({db, coll, allCluster = false, isCollectionChangeStream = false}) {
        const [changeStream, cursor] = createChangeStream({
            db,
            coll,
            allCluster,
            endOfTransactionUsable,
            startAtOperationTime,
        });
        try {
            verifyEvents({
                changeStream,
                cursor,
                isCollectionChangeStream,
                endOfTransactionChangeEvent: endOfTransactionUsable,
            });

            // Kill all shards and verify the change stream reports a resumable error.
            killShardAndTestErrorForChangeStream({
                sharding: st,
                changeStream,
                cursor,
                endOfTransactionUsable,
            });
        } finally {
            changeStream.cleanUp();
        }
    }

    it("emits the expected resharding events and reports resumable errors for a cluster-scoped change stream", function () {
        runScopeChecks({db: adminDB, coll: 1, allCluster: true});
    });

    it("emits the expected resharding events and reports resumable errors for a database-scoped change stream", function () {
        runScopeChecks({db: testDB, coll: 1});
    });

    it("emits the expected resharding events and reports resumable errors for a collection-scoped change stream", function () {
        runScopeChecks({
            db: testDB,
            coll: testColl.getName(),
            isCollectionChangeStream: true,
        });
    });
});
