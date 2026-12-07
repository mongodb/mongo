/**
 * Tests that change streams requiring endOfTransaction events work with Queryable Encryption.
 *
 * Every encrypted write runs in an internal transaction that writes the encrypted collection and its ESC
 * and ECOC state collections. The test checks that a collection stream and a whole-database stream
 * both see each such transaction closed by exactly one endOfTransaction event, and that the ESC and
 * ECOC writes belong to the same transaction as the user's write.
 *
 * @tags: [
 *   # The test is not compatible with opening change streams on secondaries.
 *   assumes_read_preference_unchanged,
 *   assumes_unsharded_collection,
 *   # The test asserts on endOfTransaction events and cannot run inside the transaction
 *   # passthroughs, which would nest the internal transactions inside their own.
 *   uses_transactions,
 *   uses_end_of_transaction_events,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   uses_change_streams,
 *   # The test runs bulkWrite, which is not allowed with a security token or in serverless.
 *   not_allowed_with_signed_security_token,
 *   command_not_supported_in_serverless,
 * ]
 */
import {isEnterpriseShell} from "jstests/fle2/libs/encrypted_client_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ChangeStreamTest, isEndOfTransactionUsable} from "jstests/libs/query/change_stream_util.js";
import {
    assertWriteIsOneClosedTransaction,
    createEncryptedCollection,
    openStreams,
    runWriteAndDrain,
} from "jstests/libs/query/change_stream_queryable_encryption_end_of_transaction_util.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (!isEnterpriseShell()) {
    jsTest.log.info("Skipping test as it requires the enterprise module");
    quit();
}

if (!isEndOfTransactionUsable(db)) {
    jsTest.log.info("Skipping test as endOfTransaction change events are not usable");
    quit();
}

describe("endOfTransaction events for queryable encryption writes", function () {
    const dbName = "encrypted_eot_testdb";
    const collName = "encrypted_eot_testcoll";

    let testDb;
    let encrypted;
    let cst;
    let streams;

    before(function () {
        // Take the database handle before the encrypted client changes the connection's settings.
        testDb = db.getMongo().getDB(dbName);
        testDb.dropDatabase();

        encrypted = createEncryptedCollection(db.getMongo(), dbName, collName);
        cst = new ChangeStreamTest(testDb);
        // A 'required' stream needs the parameter enabled when it is opened.
        streams = runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
            openStreams(cst, testDb, collName),
        );
    });

    after(function () {
        cst.cleanUp();
    });

    function run(sentinelLabel, writeFn) {
        // The encrypted writes and both streams' getMores need the parameter enabled.
        return runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
            runWriteAndDrain(cst, testDb, collName, streams, sentinelLabel, writeFn),
        );
    }

    // Runs a bulkWrite against the encrypted collection. Queryable Encryption supports bulkWrite
    // only on a single namespace.
    function bulkWrite(ops) {
        const res = assert.commandWorked(
            encrypted.client.getDB().eadminCommand({
                bulkWrite: 1,
                ops,
                nsInfo: [{ns: `${dbName}.${collName}`}],
            }),
        );
        assert.eq(0, res.nErrors, "bulkWrite reported errors", {res});
    }

    it("closes the transaction of an insert", function () {
        const result = run("insert", () =>
            assert.commandWorked(
                encrypted.ecoll.einsert({_id: 0, first: "frodo", last: "baggins"}),
            ),
        );
        assertWriteIsOneClosedTransaction(encrypted, result, "insert");
    });

    it("closes the transaction of a replace", function () {
        const result = run("replace", () => {
            assert.commandWorked(encrypted.ecoll.einsert({_id: 1, first: "sam", last: "gamgee"}));
            assert.commandWorked(
                encrypted.ecoll.ereplaceOne({last: "gamgee"}, {first: "rosie", last: "cotton"}),
            );
        });
        assertWriteIsOneClosedTransaction(encrypted, result, "replace");
    });

    it("closes the transactions of an update", function () {
        // A queryable encryption update can issue more than one internal transaction (for example
        // one that pulls stale tags from '__safeContent__'). 'runWriteAndDrain' checks that every
        // one of them is closed.
        const result = run("update", () => {
            assert.commandWorked(encrypted.ecoll.einsert({_id: 2, first: "merry", last: "took"}));
            assert.commandWorked(
                encrypted.ecoll.eupdateOne({last: "took"}, {$set: {first: "pippin"}}),
            );
        });
        assertWriteIsOneClosedTransaction(encrypted, result, "update");
    });

    it("closes the transaction of a delete", function () {
        const result = run("delete", () => {
            assert.commandWorked(
                encrypted.ecoll.einsert({_id: 3, first: "paladin", last: "brandybuck"}),
            );
            assert.commandWorked(encrypted.ecoll.edeleteOne({last: "brandybuck"}));
        });
        // A delete does not write the state collections.
        assertWriteIsOneClosedTransaction(encrypted, result, "delete", {
            writesStateCollections: false,
        });
    });

    it("closes the transaction of every document in a bulkWrite insert", function () {
        // Queryable Encryption allows several operations in one bulkWrite only if all are inserts.
        // Each document is inserted by its own internal transaction.
        const result = run("bulk_insert", () =>
            bulkWrite([
                {insert: 0, document: {_id: 10, first: "bilbo", last: "baggins"}},
                {insert: 0, document: {_id: 11, first: "gandalf", last: "grey"}},
            ]),
        );
        // 'runWriteAndDrain' already checked that each transaction has exactly one EOT event. Check
        // every insert transaction on its own, so that each one is seen by both streams and writes
        // the state collections.
        const edc = `${dbName}.${collName}`;
        const insertTxns = [...result.dbTxns].filter(([_, txn]) =>
            txn.data.some((e) => e.operationType === "insert" && e.ns.db + "." + e.ns.coll === edc),
        );
        assert.eq(2, insertTxns.length, "expected one transaction per inserted document", {
            dbTxns: [...result.dbTxns],
        });
        for (const [id, txn] of insertTxns) {
            assertWriteIsOneClosedTransaction(
                encrypted,
                {dbTxns: new Map([[id, txn]]), collTxns: result.collTxns},
                "insert",
            );
        }
    });

    it("closes the transactions of a bulkWrite update", function () {
        const result = run("bulk_update", () => {
            assert.commandWorked(
                encrypted.ecoll.einsert({_id: 12, first: "boromir", last: "gondor"}),
            );
            bulkWrite([
                {update: 0, filter: {last: "gondor"}, updateMods: {$set: {first: "faramir"}}},
            ]);
        });
        assertWriteIsOneClosedTransaction(encrypted, result, "update");
    });

    it("closes the transaction of a bulkWrite delete", function () {
        const result = run("bulk_delete", () => {
            assert.commandWorked(encrypted.ecoll.einsert({_id: 13, first: "gimli", last: "durin"}));
            bulkWrite([{delete: 0, filter: {last: "durin"}}]);
        });
        assertWriteIsOneClosedTransaction(encrypted, result, "delete", {
            writesStateCollections: false,
        });
    });
});
