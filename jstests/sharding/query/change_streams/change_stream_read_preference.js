// Tests that change streams and their update lookups obey the read preference specified by the
// user.
// @tags: [
//   requires_majority_read_concern,
//   requires_profiling,
//   # The implicit v2 ignoreRemovedShards suite does a historical-placement scan that exceeds
//   # its five-minute deadline under TSAN.
//   tsan_incompatible,
//   uses_change_streams,
// ]
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {enableLocalReadLogs} from "jstests/libs/local_reads.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    profilerHasAtLeastOneMatchingEntryOrThrow,
    profilerHasSingleMatchingEntryOrThrow,
    profilerHasZeroMatchingEntriesOrThrow,
} from "jstests/libs/profiler.js";
import {
    withChangeStreamTest,
    observePostImageLookup,
    changeStreamPassthroughType,
    ChangeStreamWatchMode,
} from "jstests/libs/query/change_stream_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {ClusteredCollectionUtil} from "jstests/libs/clustered_collections/clustered_collection_util.js";

describe("change stream and update lookup read preference", function () {
    const dbName = jsTestName();
    let st;
    let db;
    let coll;

    // Opens an updateLookup change stream with the given read preference, applies 'update' to both
    // documents, and asserts that both the stream and its post-image update lookup ran on the node
    // selected by the read preference (the primary or the lone secondary of each shard).
    function runReadPreferenceTest({comment, readPreference, nodeUnderTest}) {
        const ns = coll.getFullName();
        withChangeStreamTest(db, function (cst) {
            const stream = cst.startWatchingChanges({
                collection: coll,
                pipeline: [{$changeStream: {fullDocument: "updateLookup"}}],
                aggregateOptions: {comment, $readPreference: readPreference},
            });

            assert.commandWorked(coll.update({_id: -1}, {$set: {updated: true}}));
            assert.commandWorked(coll.update({_id: 1}, {$set: {updated: true}}));

            // The updates above use the default write concern, so their change events are not yet
            // readable by the majority-read change stream: a change event (and its post-image
            // lookup) only surfaces once it is majority-committed. Applying an update on a
            // secondary is itself an _id idhack that records an '_id_' index access, so wait for
            // both replica sets to reach the commit point, making the events immediately
            // deliverable and leaving the update lookup as the only in-window access.
            FixtureHelpers.awaitLastOpCommitted(db);

            // Consume both updates while observing where the post-image lookup ran on each shard.
            let changes;
            const lookupFn = () => (changes = cst.getNextChanges(stream, 2));
            const nodeObservationMap = observePostImageLookup({
                nodes: [st.rs0, st.rs1].map(nodeUnderTest),
                ns,
                comment,
                fn: lookupFn,
            });
            // Under the transactions passthrough both updates are wrapped into one transaction,
            // so the stream may deliver their events in either order. The read-preference checks
            // below do not depend on which update arrives first.
            assert.sameMembers(
                [
                    {_id: -1, updated: true},
                    {_id: 1, updated: true},
                ],
                changes.map((change) => change.fullDocument),
            );

            for (const [node, observation] of nodeObservationMap) {
                const nodeDB = node.getDB(dbName);

                // The change stream itself runs on the read-preference-selected node. There might be
                // more than one entry if we needed multiple getMores to retrieve the changes.
                // TODO SERVER-31650 We have to use 'originatingCommand' here and look for the getMore
                // because the initial aggregate will not show up.
                // Under whole-cluster passthrough, the stream's getMore is upconverted to run
                // against 'admin', so its profiler entry lands there instead of the test db.
                const isWholeClusterPassthrough =
                    changeStreamPassthroughType() === ChangeStreamWatchMode.kCluster;
                profilerHasAtLeastOneMatchingEntryOrThrow({
                    profileDB: isWholeClusterPassthrough ? node.getDB("admin") : nodeDB,
                    filter: {"originatingCommand.comment": comment},
                });

                // The post-image update lookup runs on the same node.
                const routedLookupFilter = {
                    op: "command",
                    ns: ns,
                    "command.comment": comment,
                    "command.aggregate": coll.getName(),
                    // Filter out any profiler entries with a stale config - this can be the first
                    // read on this node with a readConcern specified, which enforces shard version.
                    errCode: {$ne: ErrorCodes.StaleConfig},
                };
                if (observation.isRunningOptimizedUpdateLookup) {
                    // Only non-clustered collections record _id use.
                    if (!ClusteredCollectionUtil.isCollectionClustered(coll)) {
                        // Optimized: read locally via an _id index scan, with no routed 'aggregate'.
                        assert.eq(
                            observation.indexOpsDelta["_id_"],
                            1,
                            `${node.host} should read locally. indexOpsDelta: ${toJsonForLog(observation.indexOpsDelta)}`,
                        );
                    }

                    profilerHasZeroMatchingEntriesOrThrow({
                        profileDB: nodeDB,
                        filter: routedLookupFilter,
                    });
                } else if (observation.localReadCount === 0) {
                    // Legacy: the update lookup is a separately-routed 'aggregate' on the same node.
                    profilerHasSingleMatchingEntryOrThrow({
                        profileDB: nodeDB,
                        filter: routedLookupFilter,
                    });
                }
            }
        });
    }

    before(function () {
        st = new ShardingTest({
            name: "change_stream_read_pref",
            shards: 2,
            rs: {
                nodes: 2,
                setParameter: {
                    // Use a higher frequency for periodic noops to speed up the test.
                    periodicNoopIntervalSecs: 1,
                    writePeriodicNoops: true,
                    // Disable mirrored reads to avoid extra '_id_' index access.
                    mirrorReads: {samplingRate: 0.0, targetedMirroring: {samplingRate: 0.0}},
                },
            },
        });

        db = st.s0.getDB(dbName);
        coll = db[jsTestName()];

        // Enable sharding on the test DB and ensure its primary is st.shard0.shardName.
        assert.commandWorked(
            db.adminCommand({
                enableSharding: db.getName(),
                primaryShard: st.rs0.getURL(),
            }),
        );

        // Shard the test collection on _id.
        assert.commandWorked(db.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}));

        // Split the collection into 2 chunks: [MinKey, 0), [0, MaxKey].
        assert.commandWorked(db.adminCommand({split: coll.getFullName(), middle: {_id: 0}}));

        // Move the [0, MaxKey] chunk to st.shard1.shardName.
        assert.commandWorked(
            db.adminCommand({
                moveChunk: coll.getFullName(),
                find: {_id: 1},
                to: st.rs1.getURL(),
                _waitForDelete: true,
            }),
        );

        // Turn on the profiler and local-read logging on every node. Also profile 'admin' on each
        // node, since under whole-cluster passthrough the stream's own getMore is upconverted to
        // run there instead of the test db.
        for (let rs of [st.rs0, st.rs1]) {
            for (let node of [rs.getPrimary(), rs.getSecondary()]) {
                assert.commandWorked(node.getDB(dbName).setProfilingLevel(2));
                assert.commandWorked(node.getDB("admin").setProfilingLevel(2));
                enableLocalReadLogs(node);
            }
        }
    });

    beforeEach(function () {
        // Write a document to each chunk.
        assert.commandWorked(coll.insert({_id: -1}, {writeConcern: {w: "majority"}}));
        assert.commandWorked(coll.insert({_id: 1}, {writeConcern: {w: "majority"}}));
    });

    afterEach(function () {
        // Drop all documents.
        assert.commandWorked(coll.deleteMany({}));
        FixtureHelpers.awaitLastOpCommitted(db);
    });

    after(function () {
        st.stop();
    });

    it("targets the primary by default", function () {
        runReadPreferenceTest({
            comment: "change stream against primary",
            readPreference: {mode: "primary"},
            nodeUnderTest: (rs) => rs.getPrimary(),
        });
    });

    it("targets a secondary with readPreference 'secondary'", function () {
        runReadPreferenceTest({
            comment: "change stream against secondary",
            readPreference: {mode: "secondary"},
            nodeUnderTest: (rs) => rs.getSecondary(),
        });
    });
});
