/**
 * The session table command reports complete records on each data-bearing member.
 * @tags: [requires_replication, uses_transactions, uses_prepare_transaction, multiversion_incompatible]
 */
import {PrepareHelpers} from "jstests/core/txns/libs/prepare_helpers.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("getSessionTable", function () {
    let rst;
    let primary;
    const read = (node) => assert.commandWorked(node.adminCommand({getSessionTable: 1}));

    // This test is the only writer. Check the full record on each node before the next write.
    function assertRecord(session, expectedState) {
        rst.awaitReplication();
        for (const node of rst.nodes) {
            const transactions = node.getDB("config").transactions;
            const txnDoc = transactions.findOne({"_id.id": session.getSessionId().id});
            assert(txnDoc, "Missing config.transactions document", {host: node.host});
            const entries = read(node).entries;
            assert.eq(
                transactions.countDocuments({}),
                entries.length,
                "Unexpected session table size",
                {
                    host: node.host,
                },
            );
            const record = entries.find(
                (entry) => bsonUnorderedFieldsCompare(entry._id, txnDoc._id) === 0,
            );
            assert(record, "Missing in-memory record", {host: node.host, txnDoc});
            assert.eq(expectedState, record.state);
            assert.docEq(txnDoc, record);
        }
    }

    beforeEach(function () {
        rst = new ReplSetTest({
            nodes: [{}, {rsConfig: {priority: 0}}],
            nodeOptions: {
                setParameter: {
                    featureFlagAsyncSessionTablePersistence: true,
                    // TODO (SERVER-141677): The pipelined applier on disaggregated standbys
                    // doesn't install session records yet. Exercise both nodes with the classic applier.
                    featureFlagPipelinedOplogApplier: false,
                },
            },
        });
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();
        rst.getSecondary().setSecondaryOk();
        assert.commandWorked(primary.getDB("test").createCollection("session_table"));
    });
    afterEach(function () {
        rst.stopSet();
    });

    it("starts empty and is admin-only", function () {
        for (const node of rst.nodes) {
            const table = read(node);
            assert(table.enabled);
            assert.eq([], table.entries);
        }
        assert.commandFailed(primary.getDB("test").runCommand({getSessionTable: 1}));
        assert.commandFailedWithCode(
            primary.adminCommand({getSessionTable: 1, writeConcern: {w: 1}}),
            ErrorCodes.InvalidOptions,
        );
        assert.commandFailedWithCode(
            primary.adminCommand({getSessionTable: 1, readConcern: {level: "majority"}}),
            ErrorCodes.InvalidOptions,
        );
    });

    it("returns a retryable write and a committed transaction on primary and secondary", function () {
        const session = primary.startSession({causalConsistency: false});
        try {
            const database = session.getDatabase("test");
            assert.commandWorked(
                database.runCommand({
                    insert: "session_table",
                    documents: [{_id: 1}],
                    txnNumber: NumberLong(1),
                }),
            );
            assertRecord(session, undefined);
        } finally {
            session.endSession();
        }
        const txnSession = primary.startSession({causalConsistency: false});
        try {
            txnSession.startTransaction();
            assert.commandWorked(txnSession.getDatabase("test").session_table.insert({_id: 2}));
            assert.commandWorked(txnSession.commitTransaction_forTesting());
            assertRecord(txnSession, "committed");
        } finally {
            txnSession.endSession();
        }
    });

    it("returns a prepared transaction, then its committed record", function () {
        const session = primary.startSession({causalConsistency: false});
        let prepared = false;
        try {
            session.startTransaction();
            assert.commandWorked(session.getDatabase("test").session_table.insert({_id: 3}));
            const timestamp = PrepareHelpers.prepareTransaction(session);
            prepared = true;
            assertRecord(session, "prepared");
            assert.commandWorked(PrepareHelpers.commitTransaction(session, timestamp));
            prepared = false;
            assertRecord(session, "committed");
        } finally {
            if (prepared) {
                assert.commandWorked(session.abortTransaction_forTesting());
            }
            session.endSession();
        }
    });
});
