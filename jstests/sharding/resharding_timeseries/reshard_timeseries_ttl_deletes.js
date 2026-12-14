/**
 * Verify that TTL deletes on timeseries collections are performed on
 * - the resharding source collection and copied to the resharding temporary collection.
 * - the resharded collection after resharding is complete.
 * @tags: [
 *    requires_fcv_83,
 * ]
 */

import {
    areViewlessTimeseriesEnabled,
    getTimeseriesBucketsColl,
    getTimeseriesCollForDDLOps,
} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {DiscoverTopology} from "jstests/libs/discover_topology.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {TTLUtil} from "jstests/libs/ttl/ttl_util.js";
import {ReshardingTest} from "jstests/sharding/libs/resharding_test_fixture.js";

const reshardingTest = new ReshardingTest({numDonors: 2, numRecipients: 2, ttlMonitorSleepSecs: 1});
reshardingTest.setup();

const ns = "reshardingDb.coll";
const donorShardNames = reshardingTest.donorShardNames;
const recipientShardNames = reshardingTest.recipientShardNames;

const timeseriesInfo = {
    timeField: "ts",
    metaField: "metaTest",
    bucketMaxSpanSeconds: 3600,
    bucketRoundingSeconds: 3600,
};
const expireAfterSeconds = 5;
const bucketMaxSpanSeconds = 3600;
const st = reshardingTest._st;
reshardingTest.createUnshardedCollection({
    ns: ns,
    collOptions: {
        timeseries: timeseriesInfo,
        expireAfterSeconds: expireAfterSeconds,
    },
});
const coll = reshardingTest.createShardedCollection({
    ns: ns,
    // "metaTest.x" is the user-facing field; it will be translated internally to {"meta.x": 1}.
    shardKeyPattern: {"metaTest.x": 1},
    chunks: [
        {min: {"meta.x": MinKey}, max: {"meta.x": 0}, shard: donorShardNames[0]},
        {min: {"meta.x": 0}, max: {"meta.x": MaxKey}, shard: donorShardNames[1]},
    ],
    shardCollOptions: {timeseries: timeseriesInfo},
});
const db = coll.getDB();

function assertNumOfDocs(expected) {
    assert.soon(
        () => {
            const docs = st.s0.getCollection(ns).find({}).toArray();
            if (expected !== docs.length) {
                jsTestLog(
                    "Didn't find expected number of documents, trying again. Found: " +
                        tojson(docs),
                );
            }
            return expected === docs.length;
        },
        "Expected " + expected + " docs in the collection.",
    );
}

function insertDocsToBeDeleted() {
    // Insert two documents in the same, already expired bucket. Expect the TTL monitor to delete
    // them. Buckets are aligned to the hour, so place both docs mid-bucket in the hour containing
    // "2 hours ago". They can't straddle a bucket boundary, and the bucket is always expired.
    const nowMs = new Date().getTime();
    const bucketMs = bucketMaxSpanSeconds * 1000;
    const bucketStart = Math.floor((nowMs - 2 * bucketMs) / bucketMs) * bucketMs;
    const maxTime = new Date(bucketStart + bucketMs / 2);
    const minTime = new Date(maxTime.getTime() - 1000 * 5 * 60);
    assert.commandWorked(
        coll.insert([
            {data: 3, ts: minTime, metaTest: {x: -2, y: -2}},
            {data: 4, ts: maxTime, metaTest: {x: -2, y: -2}},
        ]),
    );
}

// Insert initial documents that must survive for the whole test. Bucket _ids are aligned to the
// hour and a bucket expires shortly after its aligned hour plus the bucket span has passed, so a
// document timestamped "now" could expire mid-test if the test starts just before an hour boundary.
// Use a timestamp in the future so that its bucket cannot expire regardless of when the test runs.
const survivorTime = new Date(Date.now() + 24 * 3600 * 1000);
assert.commandWorked(
    coll.insert([
        {data: 1, ts: survivorTime, metaTest: {x: -1, y: 1}},
        {data: 2, ts: survivorTime, metaTest: {x: 1, y: -1}},
    ]),
);
assertNumOfDocs(2);

const mongos = coll.getMongo();
const topology = DiscoverTopology.findConnectedNodes(mongos);
const donor0 = new Mongo(topology.shards[donorShardNames[0]].primary);
const donor1 = new Mongo(topology.shards[donorShardNames[1]].primary);
const recipient0 = new Mongo(topology.shards[recipientShardNames[0]].primary);

const hangTTLMonitorFP = configureFailPoint(donor0, "hangTTLMonitorBetweenPasses");
hangTTLMonitorFP.wait();
insertDocsToBeDeleted();
assertNumOfDocs(4);

reshardingTest.withReshardingInBackground(
    {
        // "metaTest.y" is the user-facing field; it will be translated internally to {"meta.y": 1}.
        newShardKeyPattern: {"metaTest.y": 1},
        newChunks: [
            {min: {"meta.y": MinKey}, max: {"meta.y": 0}, shard: recipientShardNames[0]},
            {min: {"meta.y": 0}, max: {"meta.y": MaxKey}, shard: recipientShardNames[1]},
        ],
    },
    () => {
        reshardingTest.awaitCloneTimestampChosen();
        hangTTLMonitorFP.off();

        // Refresh donor shards to avoid staleConfig errors.
        if (!FeatureFlagUtil.isPresentAndEnabled(donor0, "AuthoritativeShardsCRUD")) {
            assert.commandWorked(donor0.adminCommand({_flushRoutingTableCacheUpdates: ns}));
            assert.commandWorked(donor1.adminCommand({_flushRoutingTableCacheUpdates: ns}));
        }

        // Wait for TTL to delete the docs on the source
        // collection.
        TTLUtil.waitForPass(donor0.getDB(db.getName()));
        assertNumOfDocs(2);
    },
);

// Verify that donor has delete oplog entry and recipient has a corresponding oplog entry.
const ttlDeleteEntryDonor = donor0
    .getCollection("local.oplog.rs")
    .find({"op": "d", "ns": getTimeseriesCollForDDLOps(db, coll).getFullName()})
    .toArray();
assert.eq(1, ttlDeleteEntryDonor.length, ttlDeleteEntryDonor);

const ttlDeleteEntryRecipient = recipient0
    .getCollection("local.oplog.rs")
    .find({"op": "d", "ns": {"$regex": "^" + db.getName()}})
    .toArray();
assert.eq(1, ttlDeleteEntryRecipient.length, ttlDeleteEntryRecipient);
if (areViewlessTimeseriesEnabled(db)) {
    assert(ttlDeleteEntryRecipient[0].ns.includes(`${db.getName()}.system.resharding`));
} else {
    assert(
        ttlDeleteEntryRecipient[0].ns.includes(
            `${db.getName()}.${getTimeseriesBucketsColl("resharding")}`,
        ),
    );
}
// Ensure TTL deletes works on the resharded collection.
const pauseTTLMonitor = configureFailPoint(
    recipient0,
    "hangTTLMonitorBetweenPasses",
    {},
    "alwaysOn",
);
pauseTTLMonitor.wait();
insertDocsToBeDeleted();
assertNumOfDocs(4);
pauseTTLMonitor.off();
TTLUtil.waitForPass(recipient0.getDB(db.getName()));
assertNumOfDocs(2);

reshardingTest.teardown();
