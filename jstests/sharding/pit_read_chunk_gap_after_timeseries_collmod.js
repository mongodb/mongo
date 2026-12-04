/**
 * A collMod changing the time-series options of a tracked time-series collection is committed to
 * the shard catalog of the shards owning chunks and of the DB primary shard, even if the latter owns
 * no chunks. The config server only bumps the placement version of the shards owning chunks, so a
 * router whose routing table predates the collMod keeps targeting the DB primary with a version it
 * still accepts. If the config server lost the DB primary's history entry for a range it donated,
 * the collMod must not leave a gap in the DB primary's shard catalog: a point-in-time read inside
 * the lost ownership period must still find the document, instead of treating the range as "not
 * owned".
 *
 * Sequence:
 *   - shard0, the DB primary, owns the only chunk. T0: insert {m: 5}. T1: shard0 donates it.
 *   - A second mongos primes its routing table (history: shard1@T1, shard0@creation).
 *   - shard1 splits the chunk and merges it back, which resets the history: shard0 no longer
 *     appears.
 *   - collMod changes the granularity. shard0's placement version does not change.
 *   - The stale mongos reads at T0: shard0 was the only owner at T0, so the read targets only
 *     shard0, which must still find the document. (Time-series reads on the meta field are
 *     scatter-gather, so any other shard owning chunks at T0 would be targeted too, and its bumped
 *     version would make the router refresh and fail the read itself.)
 *
 * @tags: [
 *   requires_fcv_90,
 *   requires_majority_read_concern,
 *   requires_timeseries,
 * ]
 */
import {getTimeseriesCollForDDLOps} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const st = new ShardingTest({
    shards: 2,
    mongos: 2,
    other: {rsOptions: {setParameter: {minSnapshotHistoryWindowInSeconds: 3600}}},
});

const dbName = jsTestName();
const collName = "coll";
const router = st.s0;
const staleRouter = st.s1;
const db = router.getDB(dbName);

// shard0 is the only shard owning chunks at T0, so the stale router targets only shard0.
const pitFind = (atClusterTime) =>
    staleRouter.getDB(dbName).runCommand({
        find: collName,
        filter: {m: {$gte: 0, $lt: 10}},
        readConcern: {level: "snapshot", atClusterTime},
    });

assert.commandWorked(
    router.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
);
assert.commandWorked(
    db.createCollection(collName, {
        timeseries: {timeField: "t", metaField: "m", granularity: "seconds"},
    }),
);
assert.commandWorked(router.adminCommand({shardCollection: `${dbName}.${collName}`, key: {m: 1}}));
const ddlNs = `${dbName}.${getTimeseriesCollForDDLOps(db, collName)}`;

const T0 = assert.commandWorked(
    db.runCommand({
        insert: collName,
        documents: [{t: ISODate("2026-01-01T00:00:00Z"), m: 5}],
        writeConcern: {w: "majority"},
    }),
).operationTime;

// T1: shard0 donates its only chunk, but remains the DB primary shard.
assert.commandWorked(
    router.adminCommand({moveChunk: ddlNs, find: {meta: 5}, to: st.shard1.shardName}),
);

// Prime the stale router with the post-migration, pre-merge routing table. The PIT read works.
assert.eq(1, assert.commandWorked(pitFind(T0)).cursor.firstBatch.length);

// The merge resets the history, dropping shard0's entry. shard0 is not involved, so its local
// catalog still holds the donated chunk with its full history.
assert.commandWorked(router.adminCommand({split: ddlNs, middle: {meta: 10}}));
assert.commandWorked(
    router.adminCommand({mergeChunks: ddlNs, bounds: [{meta: MinKey}, {meta: MaxKey}]}),
);
assert.eq(1, assert.commandWorked(pitFind(T0)).cursor.firstBatch.length);

// The collMod does not change shard0's placement version.
assert.commandWorked(db.runCommand({collMod: collName, timeseries: {granularity: "minutes"}}));

// Same read, same router, same timestamp: shard0 must still find the document.
assert.eq(1, assert.commandWorked(pitFind(T0)).cursor.firstBatch.length);

st.stop();
