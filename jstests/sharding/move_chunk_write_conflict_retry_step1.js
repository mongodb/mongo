/**
 * Tests write conflict retry during recipient collection and index creation.
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const st = new ShardingTest({shards: 2});
const dbName = "test";
const collName = "foo";
const ns = dbName + "." + collName;
const coll = st.s.getDB(dbName).getCollection(collName);
const recipient = st.rs1.getPrimary();

assert.commandWorked(
    st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
);
assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {x: 1}}));
assert.commandWorked(coll.createIndex({y: 1}));
assert.commandWorked(coll.insertMany([{x: 1, y: 1}, {x: 2, y: 2}]));

const step1 = configureFailPoint(recipient, "migrateThreadHangAtStep1");

const awaitResult = startParallelShell(
    funWithArgs(
        function (ns, toShard) {
            assert.commandWorked(
                db.adminCommand({
                    moveChunk: ns,
                    find: {x: 1},
                    to: toShard,
                    _waitForDelete: true,
                }),
            );
        },
        ns,
        st.shard1.shardName,
    ),
    st.s.port,
);

step1.wait();

const conflict = configureFailPoint(
    recipient,
    "WTWriteConflictException",
    {},
    {times: 1},
);

step1.off();

try {
    conflict.wait();
} finally {
    conflict.off();
}

const moveChunkExitCode = awaitResult();
assert.eq(0, moveChunkExitCode, "moveChunk must succeed under WCE injection");

assert.eq(2, coll.countDocuments({}));
assert.eq(2, recipient.getDB(dbName).getCollection(collName).countDocuments({}));
assert(
    recipient.getDB(dbName).getCollection(collName).getIndexes().some(
        (index) => index.name === "y_1",
    ),
);

assert.commandWorked(coll.insert({x: 3, y: 3}));
assert.eq(3, coll.countDocuments({}));

st.stop();
