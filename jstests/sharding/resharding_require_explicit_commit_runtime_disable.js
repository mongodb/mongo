/**
 * Tests that resharding can enter the critical section and commit on its own once the
 * reshardingRequireExplicitCommit server parameter is turned off at runtime.
 *
 * The resharding operation is started while the parameter is enabled, so the test first observes
 * the coordinator holding in the applying state, and then confirms that turning the parameter off
 * lets the coordinator engage the critical section without the user running
 * commitReshardCollection.
 *
 * @tags: [
 *   requires_fcv_80,
 *   uses_atclustertime,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {CreateShardedCollectionUtil} from "jstests/sharding/libs/create_sharded_collection_util.js";

const st = new ShardingTest({
    shards: 2,
    other: {
        configOptions: {
            setParameter: {
                reshardingRequireExplicitCommit: true,
                reshardingMinimumOperationDurationMillis: 0,
                reshardingDelayBeforeRemainingOperationTimeQueryMillis: 0
            },
        },
    },
});

const dbName = "reshardingDb";
const collName = "coll";
const ns = dbName + "." + collName;
const coll = st.s.getCollection(ns);

assert.commandWorked(
    st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}));
CreateShardedCollectionUtil.shardCollectionWithChunks(coll, {oldKey: 1}, [
    {min: {oldKey: MinKey}, max: {oldKey: 0}, shard: st.shard0.shardName},
    {min: {oldKey: 0}, max: {oldKey: MaxKey}, shard: st.shard1.shardName},
]);
assert.commandWorked(coll.insert([
    {_id: -1, oldKey: -10, newKey: 10},
    {_id: 1, oldKey: 10, newKey: -10},
]));

function runReshardCollection(host, ns, recipientShardName0, recipientShardName1) {
    const mongos = new Mongo(host);
    return mongos.adminCommand({
        reshardCollection: ns,
        key: {newKey: 1},
        _presetReshardedChunks: [
            {min: {newKey: MinKey}, max: {newKey: 0}, recipientShardId: recipientShardName0},
            {min: {newKey: 0}, max: {newKey: MaxKey}, recipientShardId: recipientShardName1},
        ],
    });
}

const configPrimary = st.configRS.getPrimary();
const getCoordinatorDoc = () =>
    st.s.getCollection("config.reshardingOperations").findOne({ns: ns});

// Pause the coordinator right before it engages the critical section. The failpoint is only
// reachable once the coordinator has decided to block writes, so being entered proves that the
// coordinator got there on its own.
const pauseBeforeBlockingWrites =
    configureFailPoint(configPrimary, "reshardingPauseCoordinatorBeforeBlockingWrites");

const reshardThread =
    new Thread(runReshardCollection, st.s.host, ns, st.shard0.shardName, st.shard1.shardName);
reshardThread.start();

jsTest.log("Waiting for the commit monitor to find the recipients within the commit threshold");
// This log line is emitted every time the commit monitor finds all recipients within the commit
// threshold but declines to engage the critical section.
checkLog.containsJson(configPrimary, 13828800);

// The recipients are ready, but the coordinator must stay in the applying state.
assert.eq("applying", getCoordinatorDoc().state);
assert.eq({oldKey: 1},
          st.s.getCollection("config.collections").findOne({_id: ns}).key,
          "Resharding should not have committed while reshardingRequireExplicitCommit is enabled");

jsTest.log("Turning off reshardingRequireExplicitCommit");
assert.commandWorked(
    configPrimary.adminCommand({setParameter: 1, reshardingRequireExplicitCommit: false}));

// The commit monitor re-polls the recipients at least every 30 seconds, so the coordinator is
// expected to reach the critical section within that window without any user intervention.
assert(pauseBeforeBlockingWrites.wait({maxTimeMS: 2 * 60 * 1000}),
       "Resharding never engaged the critical section after the parameter was turned off");

pauseBeforeBlockingWrites.off();

jsTest.log("Waiting for resharding to commit without commitReshardCollection");
assert.commandWorked(reshardThread.returnData());

assert.eq({newKey: 1}, st.s.getCollection("config.collections").findOne({_id: ns}).key);
assert.eq(null, getCoordinatorDoc());

st.stop();
