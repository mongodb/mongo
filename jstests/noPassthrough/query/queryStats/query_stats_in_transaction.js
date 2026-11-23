/**
 * Tests that $queryStats records whether a query shape was executed within a multi-document
 * transaction via the "inTransaction" field of the query stats key. Because "inTransaction" is a
 * key component, the same query shape run inside and outside a transaction produces two separate,
 * isolated query stats entries.
 * @tags: [requires_replication, uses_transactions]
 */
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {
    getQueryStats,
    getQueryStatsServerParameters,
    resetQueryStatsStore,
} from "jstests/libs/query/query_stats_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const dbName = jsTestName();
const collName = "coll";

// Fetches the query stats entries for "find" commands on the test collection.
function getFindEntries(conn) {
    return getQueryStats(conn, {collName, extraMatch: {"key.queryShape.command": "find"}});
}

describe("$queryStats inTransaction key field", function () {
    before(function () {
        this.rst = new ReplSetTest({nodes: 1});
        const params = getQueryStatsServerParameters();
        params.setParameter.internalQueryStatsWriteCmdSampleRate = 1;
        this.rst.startSet(params);
        this.rst.initiate();
        this.primary = this.rst.getPrimary();
        const coll = this.primary.getDB(dbName)[collName];
        assert.commandWorked(coll.insert([{v: 1}, {v: 2}, {v: 3}]));
    });

    beforeEach(function () {
        resetQueryStatsStore(this.primary, "1MB");
    });

    after(function () {
        this.rst.stopSet();
    });

    it("omits inTransaction for queries run outside a transaction", function () {
        const coll = this.primary.getDB(dbName)[collName];
        assert.eq(1, coll.find({v: {$eq: 2}}).itcount());

        const inTxn = getFindEntries(this.primary).filter((e) => e.key.inTransaction === true);
        assert.eq([], inTxn, "no in-transaction entry expected for a non-transactional query");
    });

    it("records inTransaction: true and isolates the entry for in-transaction queries", function () {
        // Run the shape outside a transaction so both variants of the entry exist.
        assert.eq(
            1,
            this.primary
                .getDB(dbName)
                [collName].find({v: {$eq: 2}})
                .itcount(),
        );

        const session = this.primary.startSession();
        try {
            const sessionColl = session.getDatabase(dbName)[collName];
            session.startTransaction();
            assert.eq(1, sessionColl.find({v: {$eq: 2}}).itcount());
            assert.commandWorked(session.commitTransaction_forTesting());
        } finally {
            session.endSession();
        }

        const entries = getFindEntries(this.primary);
        // The identical find shape run inside and outside a transaction yields two isolated entries.
        assert.eq(2, entries.length, entries);

        const inTxn = entries.filter((e) => e.key.inTransaction === true);
        const notInTxn = entries.filter((e) => !e.key.hasOwnProperty("inTransaction"));
        assert.eq(1, inTxn.length, entries);
        assert.eq(1, notInTxn.length, entries);
    });

    it("records bulkWrite ops in a transaction under a separate inTransaction key", function () {
        if (!FeatureFlagUtil.isEnabled(this.primary, "QueryStatsAdditionalWriteCommands")) {
            jsTest.log.info(
                "Skipping bulkWrite case: featureFlagQueryStatsAdditionalWriteCommands is off",
            );
            return;
        }
        const bulkCollName = collName + "_bulkWrite";
        const nsInfo = [{ns: `${dbName}.${bulkCollName}`}];
        assert.commandWorked(this.primary.getDB(dbName)[bulkCollName].insert([{v: 1}, {v: 2}]));
        resetQueryStatsStore(this.primary, "1MB");

        const ops = [
            {update: 0, filter: {v: 1}, updateMods: {$set: {a: 1}}},
            {delete: 0, filter: {v: 2}},
            {insert: 0, document: {_id: 1}},
        ];
        assert.commandWorked(
            this.primary.adminCommand({bulkWrite: 1, ops: ops.slice(0, 2), nsInfo}),
        );

        const session = this.primary.startSession();
        try {
            session.startTransaction();
            assert.commandWorked(
                session.getDatabase("admin").runCommand({bulkWrite: 1, ops, nsInfo}),
            );
            assert.commandWorked(session.commitTransaction_forTesting());
        } finally {
            session.endSession();
        }

        const getBulkWriteEntries = (op) =>
            getQueryStats(this.primary, {
                collName: bulkCollName,
                commandName: "bulkWrite",
                extraMatch: {"key.queryShape.op": op},
            });
        for (const op of ["update", "delete"]) {
            const entries = getBulkWriteEntries(op);
            assert.eq(2, entries.length, entries);
            assert.eq(1, entries.filter((e) => e.key.inTransaction === true).length, entries);
        }
        const inserts = getBulkWriteEntries("insert");
        assert.eq(1, inserts.length, inserts);
        assert.eq(true, inserts[0].key.inTransaction, inserts);
    });
});
