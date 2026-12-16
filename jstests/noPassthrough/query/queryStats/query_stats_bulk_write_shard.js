/**
 * Tests that query stats for the inserts of a bulkWrite routed through mongos are recorded on the
 * shard primaries that execute them.
 *
 * @tags: [featureFlagQueryStatsAdditionalWriteCommands]
 */
import {before, it} from "jstests/libs/mochalite.js";
import {assertAggregatedMetric, getQueryStats} from "jstests/libs/query/query_stats_utils.js";
import {describeWriteCmdQueryStatsCrossShardTests} from "jstests/libs/query/query_stats_write_cmd_utils.js";
import {findChunksUtil} from "jstests/sharding/libs/find_chunks_util.js";

// SERVER-137436 tracks per-op recording on mongos.
describeWriteCmdQueryStatsCrossShardTests("bulkWrite insert query stats on shards", (ctxFn) => {
    let ownerOfNegative, ownerOfPositive;

    before(function () {
        const {st, coll} = ctxFn();
        // Every expectation depends on which shard owns which _ids, so check the placement.
        const chunks = findChunksUtil
            .findChunksByNs(st.config, coll.getFullName())
            .sort({min: 1})
            .toArray();
        assert.eq(
            [st.shard0.shardName, st.shard1.shardName],
            chunks.map((chunk) => chunk.shard),
            "Expected negative _ids on shard0 and the others on shard1",
            {chunks},
        );
        ownerOfNegative = st.rs0.getPrimary();
        ownerOfPositive = st.rs1.getPrimary();
    });

    function runBulkWrite(ops, ordered, otherColl) {
        const {st, coll} = ctxFn();
        const nsInfo = [{ns: coll.getFullName()}];
        if (otherColl) {
            nsInfo.push({ns: otherColl.getFullName()});
        }
        return assert.commandWorked(st.s.adminCommand({bulkWrite: 1, ops, nsInfo, ordered}));
    }

    function getInsertRows(shardPrimary, collName = ctxFn().collName) {
        return getQueryStats(shardPrimary, {
            collName,
            commandName: "bulkWrite",
            extraMatch: {"key.queryShape.op": "insert"},
        });
    }

    // Asserts the shard's one bulkWrite insert row, summing over the insert runs it executed.
    // Returns the row.
    function assertInsertRow(shardPrimary, executions, nInserted, nInsertOps, collName) {
        const rows = getInsertRows(shardPrimary, collName);
        const attr = {shard: shardPrimary.host, rows};
        assert.eq(1, rows.length, "Expected one bulkWrite insert row", attr);
        const {execCount, writes} = rows[0].metrics;
        assert.eq(executions, execCount, "Unexpected execCount", attr);
        assert.eq(nInserted, writes.nInserted.sum, "Unexpected nInserted.sum", attr);
        assert.eq(nInsertOps, writes.nInsertOps.sum, "Unexpected nInsertOps.sum", attr);
        return rows[0];
    }

    function assertNoInsertRow(shardPrimary) {
        const rows = getInsertRows(shardPrimary);
        assert.eq([], rows, "Expected no bulkWrite insert row", {shard: shardPrimary.host});
    }

    it("records inserts in different namespaces on the same shard separately", function () {
        const {testDB, collName} = ctxFn();
        const otherColl = testDB[collName + "_other"];
        assert.commandWorked(testDB.createCollection(otherColl.getName()));
        try {
            // The test database's primary is on shard0, which also owns the negative _ids.
            const res = runBulkWrite(
                [
                    {insert: 0, document: {_id: -1}},
                    {insert: 0, document: {_id: -2}},
                    {insert: 1, document: {_id: 1}},
                    {insert: 1, document: {_id: 2}},
                    {insert: 0, document: {_id: -3}},
                ],
                true,
                otherColl,
            );
            assert.eq(0, res.nErrors, "Unexpected bulkWrite errors", {res});
            assertInsertRow(ownerOfNegative, 2, 3, 3);
            assertInsertRow(ownerOfNegative, 1, 2, 2, otherColl.getName());
            assertNoInsertRow(ownerOfPositive);
        } finally {
            assert(otherColl.drop());
        }
    });

    // TODO(SERVER-137437): mongos will record bulkWrite query stats with the sharded work.
    it("does not record bulkWrite query stats on mongos", function () {
        runBulkWrite([{insert: 0, document: {_id: 7}}], true);
        assertNoInsertRow(ctxFn().st.s);
    });

    for (const ordered of [true, false]) {
        it(`records each run of inserts as one execution (ordered: ${ordered})`, function () {
            // One shard owns all of these _ids; the update splits the inserts into two runs.
            const res = runBulkWrite(
                [
                    {insert: 0, document: {_id: 1}},
                    {insert: 0, document: {_id: 2}},
                    {update: 0, filter: {_id: 1}, updateMods: {$set: {a: 1}}},
                    {insert: 0, document: {_id: 3}},
                ],
                ordered,
            );
            assert.eq(0, res.nErrors, "Unexpected bulkWrite errors", {res});

            assertInsertRow(ownerOfPositive, 2, 3, 3);
            assertNoInsertRow(ownerOfNegative);
        });

        it(`records each run on the shard that owns it (ordered: ${ordered})`, function () {
            // How mongos splits these interleaved ops into per-shard commands depends on
            // 'ordered': one command per shard when unordered, one per contiguous run when ordered.
            const res = runBulkWrite(
                [
                    {insert: 0, document: {_id: -1}},
                    {insert: 0, document: {_id: 1}},
                    {insert: 0, document: {_id: -2}},
                    {insert: 0, document: {_id: 2}},
                    {insert: 0, document: {_id: 3}},
                ],
                ordered,
            );
            assert.eq(0, res.nErrors, "Unexpected bulkWrite errors", {res});

            const executions = ordered ? 2 : 1;
            const negativeRow = assertInsertRow(ownerOfNegative, executions, 2, 2);
            const positiveRow = assertInsertRow(ownerOfPositive, executions, 3, 3);

            // Each shard stamps its own runs' op counts: ordered mode's per-shard commands form
            // runs of one and two ops, unordered one run of three.
            assertAggregatedMetric(
                negativeRow.metrics.writes,
                "nInsertOps",
                ordered
                    ? {sum: 2, min: 1, max: 1, sumOfSq: 2}
                    : {sum: 2, min: 2, max: 2, sumOfSq: 4},
            );
            assertAggregatedMetric(
                positiveRow.metrics.writes,
                "nInsertOps",
                ordered
                    ? {sum: 3, min: 1, max: 2, sumOfSq: 5}
                    : {sum: 3, min: 3, max: 3, sumOfSq: 9},
            );
        });

        it(`records failed and skipped inserts in the group's ops (ordered: ${ordered})`, function () {
            // The seed is a plain insert command, so it does not add a bulkWrite insert row.
            assert.commandWorked(ctxFn().coll.insert({_id: 5}));

            // Inserting _id 5 fails with a duplicate key error; an ordered bulkWrite then skips
            // _id 6.
            const res = runBulkWrite(
                [
                    {insert: 0, document: {_id: 4}},
                    {insert: 0, document: {_id: 5}},
                    {insert: 0, document: {_id: 6}},
                ],
                ordered,
            );
            assert.eq(1, res.nErrors, "Expected the duplicate insert to fail", {res});
            const nInserted = ordered ? 1 : 2;
            assert.eq(nInserted, res.nInserted, "Unexpected nInserted", {res});

            assertInsertRow(ownerOfPositive, 1, nInserted, 3);
            assertNoInsertRow(ownerOfNegative);
        });
    }
});
