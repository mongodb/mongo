/**
 * Verifies that a multi-entry prepare replicates between a latest and a last-LTS node in both
 * directions. A latest primary's prepare entry carries the transaction's 'startOpTime' in its
 * applyOps object, which a last-LTS secondary ignores (SERVER-141337). A last-LTS primary's prepare
 * entry doesn't carry it, so a latest secondary falls back to the earlier entries.
 *
 * @tags: [
 *   uses_transactions,
 *   uses_prepare_transaction,
 *   requires_persistence,
 * ]
 */

import {PrepareHelpers} from "jstests/core/txns/libs/prepare_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

// Once the last LTS includes SERVER-141337, a last-LTS primary also writes 'startOpTime', so the
// last-LTS primary case no longer tests the fallback.
if (lastLTSFCV != "9.0") {
    jsTest.log.info("Skipping test because last LTS FCV is no longer 9.0");
    quit();
}

const dbName = jsTestName();
const collName = "coll";

// One operation per applyOps entry, so a two-insert transaction is a 'partialTxn' entry followed
// by the prepare entry.
const setParameter = {maxNumberOfTransactionOperationsInSingleOplogEntry: 1};

function describeMixedVersionPrepare(primaryBinVersion, secondaryBinVersion) {
    // Only a latest primary writes 'startOpTime' into the prepare entry.
    const primaryWritesStartOpTime = primaryBinVersion === "latest";

    describe(`prepare on a ${primaryBinVersion} primary, replicated to a ${secondaryBinVersion} secondary`, function () {
        let rst;

        before(function () {
            rst = new ReplSetTest({
                nodes: [
                    {binVersion: primaryBinVersion, rsConfig: {priority: 2}, setParameter},
                    {binVersion: secondaryBinVersion, rsConfig: {priority: 1}, setParameter},
                ],
            });
            rst.startSet();
            rst.initiate();
            assert.eq(
                rst.nodes[0].host,
                rst.getPrimary().host,
                "expected node 0 to be the primary",
            );
            // Create the collection outside the transaction, so the transaction only has the
            // inserts.
            assert.commandWorked(rst.getPrimary().getDB(dbName).createCollection(collName));
        });

        after(function () {
            rst.stopSet();
        });

        it("builds the prepared record on the secondary", function () {
            const primary = rst.getPrimary();
            const session = primary.startSession();
            const sessionColl = session.getDatabase(dbName)[collName];
            const docs = [{_id: 1}, {_id: 2}];

            session.startTransaction();
            for (const doc of docs) {
                assert.commandWorked(sessionColl.insert(doc));
            }
            const prepareTimestamp = PrepareHelpers.prepareTransaction(session);
            const lsid = session.getSessionId();
            const txnNumber = session.getTxnNumber_forTesting();

            const entries = primary
                .getDB("local")
                .oplog.rs.find({"lsid.id": lsid.id, txnNumber})
                .sort({ts: 1})
                .toArray();
            assert.eq(2, entries.length, "expected a partialTxn entry and a prepare entry", {
                entries,
            });
            const [firstEntry, prepareEntry] = entries;
            assert.eq(true, prepareEntry.o.prepare, "expected the second entry to be the prepare", {
                prepareEntry,
            });
            const firstOpTime = {ts: firstEntry.ts, t: firstEntry.t};
            if (primaryWritesStartOpTime) {
                assert.docEq(
                    firstOpTime,
                    prepareEntry.o.startOpTime,
                    "the latest primary should write the first entry's optime as 'startOpTime'",
                    {prepareEntry},
                );
            } else {
                assert(
                    !prepareEntry.o.hasOwnProperty("startOpTime"),
                    "the last-LTS primary should not write 'startOpTime'",
                    {prepareEntry},
                );
            }

            // The secondary records the first entry's optime either way: a last-LTS secondary
            // ignores 'startOpTime', and a latest secondary without it uses the earlier entries.
            rst.awaitReplication();
            const txnRecord = rst
                .getSecondary()
                .getDB("config")
                .transactions.findOne({"_id.id": lsid.id});
            assert.neq(null, txnRecord, "expected a config.transactions entry on the secondary");
            assert.eq("prepared", txnRecord.state, "unexpected state", {txnRecord});
            assert.docEq(firstOpTime, txnRecord.startOpTime, "unexpected startOpTime", {txnRecord});
            assert.docEq(
                {ts: prepareEntry.ts, t: prepareEntry.t},
                txnRecord.lastWriteOpTime,
                "unexpected lastWriteOpTime",
                {txnRecord},
            );
            const primaryTxnRecord = primary
                .getDB("config")
                .transactions.findOne({"_id.id": lsid.id});
            assert.neq(
                null,
                primaryTxnRecord,
                "expected a config.transactions entry on the primary",
            );
            assert.docEq(
                primaryTxnRecord.startOpTime,
                txnRecord.startOpTime,
                "the primary and the secondary disagree on 'startOpTime'",
                {primaryTxnRecord, txnRecord},
            );

            assert.commandWorked(PrepareHelpers.commitTransaction(session, prepareTimestamp));
            session.endSession();
            rst.awaitReplication();
            for (const node of rst.nodes) {
                for (const doc of docs) {
                    assert.neq(
                        null,
                        node.getDB(dbName)[collName].findOne(doc),
                        "expected the document",
                        {
                            node: node.host,
                            doc,
                        },
                    );
                }
            }
        });
    });
}

describeMixedVersionPrepare("latest", "last-lts");
describeMixedVersionPrepare("last-lts", "latest");
