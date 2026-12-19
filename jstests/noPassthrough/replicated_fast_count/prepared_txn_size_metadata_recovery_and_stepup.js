/**
 * Tests that prepared transactions preserve per-collection size metadata ('m', including 'sz',
 * 'ct', and 'h') across secondary oplog application + step-up and oplog-chain restart recovery.
 *
 * @tags: [
 *   featureFlagReplicatedFastCount,
 *   featureFlagRecordIdsReplicated,
 *   requires_replication,
 *   requires_persistence,
 *   uses_transactions,
 *   uses_prepare_transaction,
 * ]
 */
import {PrepareHelpers} from "jstests/core/txns/libs/prepare_helpers.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {getUUIDFromListCollections} from "jstests/libs/uuid_util.js";

/**
 * Computes the expected collection hash for `collUuid` by XORing the per-op `m.h` values in the
 * prepare `applyOps` oplog entry matching `lsid` and `txnNumber`.
 */
function expectedHashFromPrepareOplog(conn, lsid, txnNumber, collUuid) {
    const res = conn
        .getDB("local")
        .oplog.rs.aggregate([
            {
                $match: {
                    "lsid.id": lsid.id,
                    txnNumber: NumberLong(txnNumber),
                    "o.prepare": true,
                },
            },
            {$unwind: "$o.applyOps"},
            {$match: {"o.applyOps.ui": collUuid}},
            {$group: {_id: null, hashes: {$push: {$ifNull: ["$o.applyOps.m.h", null]}}}},
            {
                $project: {
                    _id: 0,
                    hash: {
                        $reduce: {
                            input: "$hashes",
                            initialValue: NumberLong(0),
                            in: {$bitXor: ["$$value", "$$this"]},
                        },
                    },
                },
            },
        ])
        .toArray();
    assert.eq(1, res.length, "Expected prepare oplog entry with ops for collection", {
        lsid,
        txnNumber,
        collUuid,
    });
    assert.neq(null, res[0].hash, "Expected every prepare applyOps entry to have m.h", {
        lsid,
        txnNumber,
        collUuid,
        res,
    });
    return res[0].hash;
}

function commitPreparedTxn(conn, lsid, txnNumber, commitTimestamp) {
    const session = PrepareHelpers.createSessionWithGivenId(conn, lsid);
    assert.commandWorked(
        session.getDatabase("admin").adminCommand({
            commitTransaction: 1,
            commitTimestamp,
            txnNumber: NumberLong(txnNumber),
            autocommit: false,
        }),
    );
}

/**
 * Asserts that the `commitTransaction` oplog entry for `(lsid, txnNumber)` carries `m` with
 * `collUuid`, `expectedSize`, `expectedCount`, and `h` matching `expectedHash`.
 */
function assertCommitOplogSizeMetadata(
    conn,
    lsid,
    txnNumber,
    collUuid,
    expectedMetaLength,
    expectedSize,
    expectedCount,
    expectedHash,
) {
    const commitEntry = conn.getDB("local").oplog.rs.findOne({
        "lsid.id": lsid.id,
        txnNumber: NumberLong(txnNumber),
        "o.commitTransaction": 1,
    });
    assert.neq(null, commitEntry, "Expected commitTransaction oplog entry", {lsid, txnNumber});
    assert(Array.isArray(commitEntry.m), "Expected 'm' array on commitTransaction oplog entry", {
        commitEntry,
    });
    assert.eq(
        expectedMetaLength,
        commitEntry.m.length,
        "Expected 'm' entry for each written collection in commitTransaction oplog entry",
        {commitEntry},
    );

    const meta = commitEntry.m.find(
        (m) => m.uuid && bsonWoCompare({uuid: m.uuid}, {uuid: collUuid}) === 0,
    );
    assert.neq(undefined, meta, "Expected collection UUID in commitTransaction 'm'", {
        collUuid,
        commitEntry,
    });
    assert.eq(expectedSize, meta.sz, "commitTransaction 'm[].sz' should match prepared txn size", {
        meta,
    });
    assert.eq(
        expectedCount,
        meta.ct,
        "commitTransaction 'm[].ct' should match prepared txn doc count",
        {meta},
    );
    assert(meta.hasOwnProperty("h"), "Expected 'h' in commitTransaction 'm'", {meta});
    assert.eq(
        0,
        bsonWoCompare({h: meta.h}, {h: expectedHash}),
        "Expected commitTransaction 'm.h' to match XOR of prepare applyOps 'm.h'",
        {meta, expectedHash},
    );
}

describe("prepared transaction size metadata across step-up and restart recovery", function () {
    beforeEach(function () {
        this.rst = new ReplSetTest({
            nodes: 2,
            nodeOptions: {
                setParameter: {
                    // Disabled in fully_disabled_feature_flags.yml, so enable explicitly to verify
                    // per-document validation hash propagation on commitTransaction 'm'.
                    // TODO(SERVER-130858): Remove explicit featureFlagContinuousInternodeValidationPerDocument once enabled in all-feature-flags.
                    featureFlagContinuousInternodeValidationPerDocument: true,
                },
            },
        });
        this.rst.startSet();
        const config = this.rst.getReplSetConfig();
        // Prevent spontaneous elections so the test explicitly controls primary/secondary transitions.
        config.settings = {electionTimeoutMillis: 12 * 60 * 60 * 1000};
        this.rst.initiate(config);

        this.openPreparedTxns = 0;
        this.trackPreparedTxnOpen = () => {
            ++this.openPreparedTxns;
            TestData.skipCollectionAndIndexValidation = this.openPreparedTxns > 0;
        };
        this.trackPreparedTxnClosed = () => {
            --this.openPreparedTxns;
            TestData.skipCollectionAndIndexValidation = this.openPreparedTxns > 0;
        };
    });

    afterEach(function () {
        try {
            if (this.rst) {
                this.rst.stopSet(undefined, false, {
                    skipValidation: this.openPreparedTxns > 0,
                    skipCheckDBHashes: this.openPreparedTxns > 0,
                });
            }
        } finally {
            TestData.skipCollectionAndIndexValidation = false;
        }
    });

    it("preserves per-collection size metadata after secondary prepare, step-up, and commit", function () {
        const primary = this.rst.getPrimary();
        const secondary = this.rst.getSecondary();
        const dbName = jsTestName();
        const primaryDb = primary.getDB(dbName);
        const collections = [
            {
                name: "stepup_coll_1",
                seedDocs: [
                    {_id: 1, x: "seed_alpha"},
                    {_id: 2, x: "seed_beta"},
                    {_id: 3, x: "seed_gamma"},
                ],
                inserts: [{_id: 4, x: "inserted_delta"}],
                updates: [
                    {
                        oldDoc: {_id: 1, x: "seed_alpha"},
                        newDoc: {_id: 1, x: "updated_alpha_longer_value"},
                    },
                ],
                deletes: [{_id: 2, x: "seed_beta"}],
                expectedFinalDocs: [
                    {_id: 1, x: "updated_alpha_longer_value"},
                    {_id: 3, x: "seed_gamma"},
                    {_id: 4, x: "inserted_delta"},
                ],
            },
            {
                name: "stepup_coll_2",
                seedDocs: [
                    {_id: 5, y: "seed_epsilon"},
                    {_id: 6, y: "seed_zeta"},
                ],
                inserts: [{_id: 7, y: "inserted_eta"}],
                updates: [
                    {
                        oldDoc: {_id: 5, y: "seed_epsilon"},
                        newDoc: {_id: 5, y: "updated_epsilon_longer_value"},
                    },
                ],
                deletes: [],
                expectedFinalDocs: [
                    {_id: 5, y: "updated_epsilon_longer_value"},
                    {_id: 6, y: "seed_zeta"},
                    {_id: 7, y: "inserted_eta"},
                ],
            },
        ];

        for (const c of collections) {
            assert.commandWorked(primaryDb.createCollection(c.name));
            c.uuid = getUUIDFromListCollections(primaryDb, c.name);
            assert.commandWorked(primaryDb.getCollection(c.name).insertMany(c.seedDocs));

            const insertSize = c.inserts.reduce((sum, doc) => sum + Object.bsonsize(doc), 0);
            const updateSizeDelta = c.updates.reduce(
                (sum, {oldDoc, newDoc}) => sum + Object.bsonsize(newDoc) - Object.bsonsize(oldDoc),
                0,
            );
            const deleteSize = c.deletes.reduce((sum, doc) => sum + Object.bsonsize(doc), 0);

            c.expectedTxnSize = insertSize + updateSizeDelta - deleteSize;
            c.expectedTxnCount = c.inserts.length - c.deletes.length;
            c.expectedFinalSize = c.expectedFinalDocs.reduce(
                (sum, doc) => sum + Object.bsonsize(doc),
                0,
            );
            c.expectedFinalCount = c.expectedFinalDocs.length;
        }

        const session = primary.startSession();
        const lsid = session.getSessionId();
        session.startTransaction();
        const sessionDb = session.getDatabase(dbName);
        for (const c of collections) {
            const coll = sessionDb.getCollection(c.name);
            for (const doc of c.inserts) {
                assert.commandWorked(coll.insert(doc));
            }
            for (const {oldDoc, newDoc} of c.updates) {
                assert.commandWorked(coll.update({_id: oldDoc._id}, newDoc));
            }
            for (const doc of c.deletes) {
                assert.commandWorked(coll.remove({_id: doc._id}, {justOne: true}));
            }
        }

        const prepareTimestamp = PrepareHelpers.prepareTransaction(session);
        this.trackPreparedTxnOpen();
        const txnNumber = session.getTxnNumber_forTesting();

        this.rst.awaitReplication();
        this.rst.awaitLastOpCommitted();

        for (const c of collections) {
            c.expectedHash = expectedHashFromPrepareOplog(primary, lsid, txnNumber, c.uuid);
        }

        this.rst.stepUp(secondary);
        assert.eq(secondary, this.rst.getPrimary());
        this.rst.awaitSecondaryNodes(null, [primary]);

        commitPreparedTxn(secondary, lsid, txnNumber, prepareTimestamp);
        this.trackPreparedTxnClosed();
        this.rst.awaitReplication();

        for (const c of collections) {
            assertCommitOplogSizeMetadata(
                secondary,
                lsid,
                txnNumber,
                c.uuid,
                collections.length,
                c.expectedTxnSize,
                c.expectedTxnCount,
                c.expectedHash,
            );

            const newColl = secondary.getDB(dbName).getCollection(c.name);
            assert.eq(c.expectedFinalCount, newColl.count());
            assert.eq(c.expectedFinalSize, newColl.dataSize());
            assert.sameMembers(c.expectedFinalDocs, newColl.find().toArray());
        }
    });

    it("preserves per-collection size metadata across oplog-chain restart recovery without precise checkpoints", function () {
        // Without precise checkpoints, restart recovery reconstructs prepared transactions by
        // replaying the prepare oplog chain.
        const primary = this.rst.getPrimary();
        const dbName = jsTestName();
        const otherCollName = "advance_stable_ts_coll";
        const primaryDb = primary.getDB(dbName);
        const collections = [
            {
                name: "restart_recovery_coll_1",
                seedDocs: [
                    {_id: 10, x: "seed_theta"},
                    {_id: 20, x: "seed_iota"},
                    {_id: 30, x: "seed_kappa"},
                ],
                inserts: [{_id: 40, x: "inserted_lambda"}],
                updates: [
                    {
                        oldDoc: {_id: 10, x: "seed_theta"},
                        newDoc: {_id: 10, x: "updated_theta_longer_value"},
                    },
                ],
                deletes: [{_id: 20, x: "seed_iota"}],
                expectedFinalDocs: [
                    {_id: 10, x: "updated_theta_longer_value"},
                    {_id: 30, x: "seed_kappa"},
                    {_id: 40, x: "inserted_lambda"},
                ],
            },
            {
                name: "restart_recovery_coll_2",
                seedDocs: [
                    {_id: 50, y: "seed_mu"},
                    {_id: 60, y: "seed_nu"},
                ],
                inserts: [{_id: 70, y: "inserted_xi"}],
                updates: [
                    {
                        oldDoc: {_id: 50, y: "seed_mu"},
                        newDoc: {_id: 50, y: "updated_mu_longer_value"},
                    },
                ],
                deletes: [],
                expectedFinalDocs: [
                    {_id: 50, y: "updated_mu_longer_value"},
                    {_id: 60, y: "seed_nu"},
                    {_id: 70, y: "inserted_xi"},
                ],
            },
        ];

        for (const c of collections) {
            assert.commandWorked(primaryDb.createCollection(c.name));
            c.uuid = getUUIDFromListCollections(primaryDb, c.name);
            assert.commandWorked(primaryDb.getCollection(c.name).insertMany(c.seedDocs));

            const insertSize = c.inserts.reduce((sum, doc) => sum + Object.bsonsize(doc), 0);
            const updateSizeDelta = c.updates.reduce(
                (sum, {oldDoc, newDoc}) => sum + Object.bsonsize(newDoc) - Object.bsonsize(oldDoc),
                0,
            );
            const deleteSize = c.deletes.reduce((sum, doc) => sum + Object.bsonsize(doc), 0);

            c.expectedTxnSize = insertSize + updateSizeDelta - deleteSize;
            c.expectedTxnCount = c.inserts.length - c.deletes.length;
            c.expectedFinalSize = c.expectedFinalDocs.reduce(
                (sum, doc) => sum + Object.bsonsize(doc),
                0,
            );
            c.expectedFinalCount = c.expectedFinalDocs.length;
        }

        const session = primary.startSession();
        const lsid = session.getSessionId();
        session.startTransaction();
        const sessionDb = session.getDatabase(dbName);
        for (const c of collections) {
            const coll = sessionDb.getCollection(c.name);
            for (const doc of c.inserts) {
                assert.commandWorked(coll.insert(doc));
            }
            for (const {oldDoc, newDoc} of c.updates) {
                assert.commandWorked(coll.update({_id: oldDoc._id}, newDoc));
            }
            for (const doc of c.deletes) {
                assert.commandWorked(coll.remove({_id: doc._id}, {justOne: true}));
            }
        }

        const prepareTimestamp = PrepareHelpers.prepareTransaction(session);
        this.trackPreparedTxnOpen();
        const txnNumber = session.getTxnNumber_forTesting();

        this.rst.awaitReplication();
        for (const c of collections) {
            c.expectedHash = expectedHashFromPrepareOplog(primary, lsid, txnNumber, c.uuid);
        }

        // Advance the stable timestamp past the prepare timestamp so the prepare oplog entry is
        // in the stable checkpoint and reconstructed from the oplog chain on restart.
        assert.commandWorked(
            primaryDb
                .getCollection(otherCollName)
                .insert({_id: "advance_stable_ts"}, {writeConcern: {w: "majority"}}),
        );

        this.rst.stop(primary, undefined, {skipValidation: true});
        const restartedPrimary = this.rst.start(primary, {}, true);
        this.rst.awaitSecondaryNodes(null, [restartedPrimary]);
        this.rst.stepUp(restartedPrimary, {awaitReplicationBeforeStepUp: false});
        assert.eq(restartedPrimary, this.rst.getPrimary());

        PrepareHelpers.awaitMajorityCommitted(this.rst, prepareTimestamp);

        commitPreparedTxn(restartedPrimary, lsid, txnNumber, prepareTimestamp);
        this.trackPreparedTxnClosed();
        this.rst.awaitReplication();

        for (const c of collections) {
            assertCommitOplogSizeMetadata(
                restartedPrimary,
                lsid,
                txnNumber,
                c.uuid,
                collections.length,
                c.expectedTxnSize,
                c.expectedTxnCount,
                c.expectedHash,
            );

            const recoveredColl = restartedPrimary.getDB(dbName).getCollection(c.name);
            assert.eq(c.expectedFinalCount, recoveredColl.count());
            assert.eq(c.expectedFinalSize, recoveredColl.dataSize());
            assert.sameMembers(c.expectedFinalDocs, recoveredColl.find().toArray());
        }
    });
});
