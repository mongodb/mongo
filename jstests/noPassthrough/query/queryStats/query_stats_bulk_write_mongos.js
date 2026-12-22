/**
 * Tests that mongos records query stats for the individual update, delete and insert ops of a
 * bulkWrite command, with the same query shapes as mongod.
 *
 * @tags: [featureFlagQueryStatsAdditionalWriteCommands]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    getQueryStats,
    getWriteMetrics,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

function getBulkWriteQueryStats(conn, collName, op) {
    const extraMatch = op ? {"key.queryShape.op": op} : {};
    return getQueryStats(conn, {collName, commandName: "bulkWrite", extraMatch});
}

function getSingleBulkWriteQueryStats(conn, collName, op) {
    const rows = getBulkWriteQueryStats(conn, collName, op);
    assert.eq(1, rows.length, `Expected one bulkWrite ${op} row`, {rows});
    return rows[0];
}

function runBulkWrite(conn, ns, ops, extra = {}) {
    const res = assert.commandWorked(
        conn.adminCommand({bulkWrite: 1, ops, nsInfo: [{ns}], ...extra}),
    );
    assert.eq(0, res.nErrors, res);
    return res;
}

describe("bulkWrite query stats on mongos", function () {
    const shardedCollName = jsTestName() + "_sharded";
    const unshardedCollName = jsTestName() + "_unsharded";
    let st, testDB, shardedNs, unshardedNs;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            mongosOptions: {setParameter: {internalQueryStatsWriteCmdSampleRate: 1}},
            rsOptions: {setParameter: {internalQueryStatsWriteCmdSampleRate: 1}},
        });
        testDB = st.s.getDB("test");
        assert.commandWorked(
            st.s.adminCommand({
                enableSharding: testDB.getName(),
                primaryShard: st.shard0.shardName,
            }),
        );
        shardedNs = testDB[shardedCollName].getFullName();
        unshardedNs = testDB[unshardedCollName].getFullName();

        assert.commandWorked(st.s.adminCommand({shardCollection: shardedNs, key: {x: 1}}));
        assert.commandWorked(st.s.adminCommand({split: shardedNs, middle: {x: 0}}));
        assert.commandWorked(
            st.s.adminCommand({moveChunk: shardedNs, find: {x: 0}, to: st.shard1.shardName}),
        );
    });

    after(function () {
        st?.stop();
    });

    beforeEach(function () {
        for (const collName of [shardedCollName, unshardedCollName]) {
            assert.commandWorked(testDB[collName].deleteMany({}));
            assert.commandWorked(
                testDB[collName].insert([
                    {_id: 1, x: -2, v: 1},
                    {_id: 2, x: -1, v: 2},
                    {_id: 3, x: 1, v: 3},
                    {_id: 4, x: 2, v: 4},
                ]),
            );
        }
        resetQueryStatsStore(st.s, "1MB");
        resetQueryStatsStore(st.rs0.getPrimary(), "1MB");
    });

    it("records one row per op type with the bulkWrite op shape", function () {
        runBulkWrite(st.s, shardedNs, [
            {update: 0, filter: {v: {$lte: 2}}, updateMods: {$set: {a: 1}}, multi: true},
            {delete: 0, filter: {v: 4}},
            {insert: 0, document: {_id: 5, x: 3}},
        ]);

        const cmdNs = {db: "test", coll: shardedCollName};
        const update = getSingleBulkWriteQueryStats(st.s, shardedCollName, "update");
        assert.docEq(
            {
                cmdNs,
                command: "bulkWrite",
                op: "update",
                filter: {v: {$lte: "?number"}},
                updateMods: {$set: {a: "?number"}},
                multi: true,
                upsert: false,
            },
            update.key.queryShape,
        );
        const del = getSingleBulkWriteQueryStats(st.s, shardedCollName, "delete");
        assert.docEq(
            {
                cmdNs,
                command: "bulkWrite",
                op: "delete",
                filter: {v: {$eq: "?number"}},
                multi: false,
            },
            del.key.queryShape,
        );
        const insert = getSingleBulkWriteQueryStats(st.s, shardedCollName, "insert");
        assert.docEq(
            {cmdNs, command: "bulkWrite", op: "insert", documents: "?array<?object>"},
            insert.key.queryShape,
        );

        for (const entry of [update, del, insert]) {
            assert.eq(1, entry.metrics.execCount, entry);
            assert.gt(entry.metrics.totalExecMicros.sum, 0, entry);
        }
    });

    it("records an op that targets both shards once", function () {
        runBulkWrite(st.s, shardedNs, [
            {update: 0, filter: {x: {$gte: -10}}, updateMods: {$set: {a: 1}}, multi: true},
        ]);
        const update = getSingleBulkWriteQueryStats(st.s, shardedCollName, "update");
        assert.eq(1, update.metrics.execCount, update);
    });

    it("counts each insert op as one execution", function () {
        runBulkWrite(st.s, shardedNs, [
            {insert: 0, document: {_id: 5, x: -3}},
            {insert: 0, document: {_id: 6, x: 3}},
            {insert: 0, document: {_id: 7, x: 4}},
        ]);
        assert.eq(
            3,
            getSingleBulkWriteQueryStats(st.s, shardedCollName, "insert").metrics.execCount,
        );

        runBulkWrite(st.s, shardedNs, [
            {insert: 0, document: {_id: 8, x: 5}},
            {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
            {insert: 0, document: {_id: 9, x: 6}},
        ]);
        assert.eq(
            5,
            getSingleBulkWriteQueryStats(st.s, shardedCollName, "insert").metrics.execCount,
        );
    });

    it("computes the same query shape hash as mongod", function () {
        const ops = [
            {
                update: 0,
                filter: {$expr: {$eq: ["$v", "$$target"]}},
                updateMods: {$set: {a: 1}},
            },
            {delete: 0, filter: {v: {$gt: 3}}, multi: true},
            {insert: 0, document: {_id: 10, x: 10}},
        ];
        const extra = {let: {target: 1}};
        const shardPrimary = st.rs0.getPrimary();
        runBulkWrite(st.s, unshardedNs, ops, extra);

        // The forwarded command carries no shape hash, so the shard computes its own; equal hashes
        // show the router's shape matches the shard's for the op mongos forwards. mongos freezes
        // 'let' before both registering and forwarding, so this holds only for a constant 'let'.
        for (const op of ["update", "delete", "insert"]) {
            const routerEntry = getSingleBulkWriteQueryStats(st.s, unshardedCollName, op);
            const shardEntries = getBulkWriteQueryStats(shardPrimary, unshardedCollName, op);
            assert.eq(1, shardEntries.length, {op, shardEntries});
            assert.eq(routerEntry.queryShapeHash, shardEntries[0].queryShapeHash, {
                op,
                routerEntry,
                shardEntry: shardEntries[0],
            });
        }
    });

    it("computes a different shape than mongod for an expression-valued let", function () {
        // Known limitation: mongos freezes 'let' to {target: 1} before registering, while
        // mongod shapes the unfrozen {$add: [...]} expression.
        const ops = [
            {update: 0, filter: {$expr: {$eq: ["$v", "$$target"]}}, updateMods: {$set: {a: 1}}},
            {delete: 0, filter: {$expr: {$eq: ["$v", "$$target"]}}},
        ];
        const extra = {let: {target: {$add: [0, 1]}}};
        const shardPrimary = st.rs0.getPrimary();
        runBulkWrite(st.s, unshardedNs, ops, extra);
        resetQueryStatsStore(shardPrimary, "1MB");
        runBulkWrite(shardPrimary, unshardedNs, ops, extra);

        for (const op of ["update", "delete"]) {
            const routerEntry = getSingleBulkWriteQueryStats(st.s, unshardedCollName, op);
            const shardEntry = getSingleBulkWriteQueryStats(shardPrimary, unshardedCollName, op);
            assert.neq(routerEntry.queryShapeHash, shardEntry.queryShapeHash, {
                op,
                routerEntry,
                shardEntry,
            });
        }
    });

    it("records failed ops and ops skipped after an ordered failure", function () {
        // Op B fails during execution (it modifies _id), so op C never runs when ordered.
        const res = assert.commandWorked(
            st.s.adminCommand({
                bulkWrite: 1,
                ops: [
                    {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
                    {update: 0, filter: {v: 2}, updateMods: {$set: {_id: 9}}},
                    {delete: 0, filter: {v: 4}},
                ],
                nsInfo: [{ns: unshardedNs}],
                ordered: true,
            }),
        );
        assert.eq(1, res.nErrors, res);

        // TODO SERVER-141861: Don't record the failed update or the skipped delete, like mongod.
        const shardPrimary = st.rs0.getPrimary();
        const routerUpdates = getBulkWriteQueryStats(st.s, unshardedCollName, "update");
        const shardUpdates = getBulkWriteQueryStats(shardPrimary, unshardedCollName, "update");
        assert.eq(2, routerUpdates.length, "Unexpected router update rows", {routerUpdates});
        assert.eq(1, shardUpdates.length, "Unexpected shard update rows", {shardUpdates});
        const routerDeletes = getBulkWriteQueryStats(st.s, unshardedCollName, "delete");
        const shardDeletes = getBulkWriteQueryStats(shardPrimary, unshardedCollName, "delete");
        assert.eq(1, routerDeletes.length, "Unexpected router delete rows", {routerDeletes});
        assert.eq(0, shardDeletes.length, "Unexpected shard delete rows", {shardDeletes});
    });

    it("records update and delete ops again when a retry replays them", function () {
        const ops = [
            {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
            {delete: 0, filter: {v: 2}},
            {insert: 0, document: {_id: 5, x: -5}},
        ];
        const retryable = {lsid: {id: UUID()}, txnNumber: NumberLong(1)};
        const shardPrimary = st.rs0.getPrimary();
        runBulkWrite(st.s, unshardedNs, ops, retryable);
        const retry = runBulkWrite(st.s, unshardedNs, ops, retryable);
        assert.sameMembers([0, 1, 2], retry.retriedStmtIds, retry);

        // TODO SERVER-141861: Don't record the replayed update and delete again, like mongod.
        for (const op of ["update", "delete", "insert"]) {
            const routerEntry = getSingleBulkWriteQueryStats(st.s, unshardedCollName, op);
            const shardEntry = getSingleBulkWriteQueryStats(shardPrimary, unshardedCollName, op);
            assert.eq(2, routerEntry.metrics.execCount, "Unexpected router execCount", {
                op,
                routerEntry,
            });
            assert.eq(op === "insert" ? 2 : 1, shardEntry.metrics.execCount, {op, shardEntry});
        }
    });

    it("records an update that changes the owning shard once", function () {
        const res = runBulkWrite(
            st.s,
            shardedNs,
            [{update: 0, filter: {x: -2}, updateMods: {$set: {x: 5}}}],
            {lsid: {id: UUID()}, txnNumber: NumberLong(1)},
        );
        assert.eq(1, res.nModified, res);
        assert.eq(5, testDB[shardedCollName].findOne({_id: 1}).x);

        // TODO SERVER-121267: Assert the update's metrics once WCOS propagates them.
        // TODO SERVER-141861: Record the update only once the document has moved.
        const update = getSingleBulkWriteQueryStats(st.s, shardedCollName, "update");
        assert.eq(1, update.metrics.execCount, update);
        // The delete and insert that move the document are not attributed to the update.
        const writes = getWriteMetrics(update.metrics);
        assert.eq(0, writes.nDeleted.sum, "Unexpected nDeleted", {update});
        assert.eq(0, writes.nInserted.sum, "Unexpected nInserted", {update});
    });

    it("records an update that changes the owning shard in a transaction once", function () {
        const session = st.s.startSession();
        session.startTransaction();
        const res = assert.commandWorked(
            session.getDatabase("admin").runCommand({
                bulkWrite: 1,
                ops: [{update: 0, filter: {x: -2}, updateMods: {$set: {x: 5}}}],
                nsInfo: [{ns: shardedNs}],
            }),
        );
        assert.eq(0, res.nErrors, res);
        assert.commandWorked(session.commitTransaction_forTesting());
        session.endSession();
        assert.eq(5, testDB[shardedCollName].findOne({_id: 1}).x);

        const update = getSingleBulkWriteQueryStats(st.s, shardedCollName, "update");
        assert.eq(1, update.metrics.execCount, update);
    });

    it("does not record explain", function () {
        assert.commandWorked(
            st.s.adminCommand({
                explain: {
                    bulkWrite: 1,
                    ops: [{update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}}],
                    nsInfo: [{ns: shardedNs}],
                },
            }),
        );
        assert.eq([], getBulkWriteQueryStats(st.s, shardedCollName));
    });
});
