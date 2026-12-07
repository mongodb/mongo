/**
 * Tests that a mongos change stream requiring endOfTransaction events works with Queryable
 * Encryption on a sharded cluster, including when one encrypted write becomes a cross-shard transaction.
 *
 * The ESC and ECOC state collections are unsharded and live on the database's primary shard
 * (shard0). The encrypted collection is sharded on the unencrypted field 'last', with the chunk
 * for 'last' < "m" on shard0 and the chunk for 'last' >= "m" on shard1. An encrypted write to a document
 * with 'last' < "m" is therefore a single-shard transaction, and a write to a document with
 * 'last' >= "m" is a cross-shard transaction that commits through two-phase commit.
 *
 * @tags: [
 *   assumes_stable_shard_list,
 *   featureFlagChangeStreamPreciseShardTargeting,
 *   featureFlagChangeStreamReaderV2,
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   requires_fcv_90,
 *   requires_sharding,
 *   uses_change_streams,
 *   uses_multi_shard_transaction,
 *   uses_transactions,
 * ]
 */
import {isEnterpriseShell} from "jstests/fle2/libs/encrypted_client_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {assertCommitTimestamp, ChangeStreamTest} from "jstests/libs/query/change_stream_util.js";
import {
    assertWriteIsOneClosedTransaction,
    createEncryptedCollection,
    openStreams,
    runWriteAndDrain,
} from "jstests/libs/query/change_stream_queryable_encryption_end_of_transaction_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {runWithParamsAllNonConfigNodes} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

if (!isEnterpriseShell()) {
    jsTest.log.info("Skipping test as it requires the enterprise module");
    quit();
}

describe("endOfTransaction with queryable encryption on a sharded cluster", function () {
    const dbName = jsTestName();
    const collName = "encrypted_coll";
    const ns = `${dbName}.${collName}`;

    let st;
    let testDb;
    let encrypted;
    let cst;
    let streams;

    before(function () {
        st = new ShardingTest({
            shards: 2,
            rs: {nodes: 1, setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1}},
            other: {
                configOptions: {
                    setParameter: {writePeriodicNoops: true, periodicNoopIntervalSecs: 1},
                },
            },
        });
        st.stopBalancer();

        const mongos = st.s;
        testDb = mongos.getDB(dbName);
        assert.commandWorked(
            mongos.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        encrypted = createEncryptedCollection(mongos, dbName, collName);

        // Shard the encrypted collection on an unencrypted field and place the upper half on
        // shard1.
        assert.commandWorked(mongos.adminCommand({shardCollection: ns, key: {last: 1}}));
        assert.commandWorked(mongos.adminCommand({split: ns, middle: {last: "m"}}));
        assert.commandWorked(
            mongos.adminCommand({moveChunk: ns, find: {last: "took"}, to: st.shard1.shardName}),
        );

        cst = new ChangeStreamTest(testDb);
        // A 'required' stream needs the parameter enabled when it is opened.
        streams = runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
            openStreams(cst, testDb, collName),
        );
    });

    after(function () {
        cst.cleanUp();
        st.stop();
    });

    function run(sentinelLabel, writeFn) {
        // The encrypted writes and both streams' getMores need the parameter enabled.
        return runWithParamsAllNonConfigNodes(testDb, {allowEndOfTransaction: true}, () =>
            runWriteAndDrain(cst, testDb, collName, streams, sentinelLabel, writeFn),
        );
    }

    it("closes a single-shard transaction without a commit timestamp", function () {
        // The encrypted collection and the state collections are all on shard0.
        const result = run("single_shard_insert", () =>
            assert.commandWorked(
                encrypted.ecoll.einsert({_id: 0, first: "frodo", last: "baggins"}),
            ),
        );
        const dbTxn = assertWriteIsOneClosedTransaction(encrypted, result, "insert");
        assertCommitTimestamp(dbTxn.eot, false);
    });

    it("closes a cross-shard transaction with a commit timestamp", function () {
        // The encrypted collection is on shard1 and the state collections are on shard0, so the
        // write commits through two-phase commit.
        const result = run("cross_shard_insert", () =>
            assert.commandWorked(encrypted.ecoll.einsert({_id: 1, first: "pippin", last: "took"})),
        );
        const dbTxn = assertWriteIsOneClosedTransaction(encrypted, result, "insert");
        assertCommitTimestamp(dbTxn.eot, true);
    });

    it("closes the transactions of a cross-shard update and delete", function () {
        let result = run("cross_shard_update", () => {
            assert.commandWorked(encrypted.ecoll.einsert({_id: 2, first: "sam", last: "yates"}));
            assert.commandWorked(
                encrypted.ecoll.eupdateOne({last: "yates"}, {$set: {first: "rosie"}}),
            );
        });
        assertWriteIsOneClosedTransaction(encrypted, result, "update");

        result = run("cross_shard_delete", () =>
            assert.commandWorked(encrypted.ecoll.edeleteOne({last: "yates"})),
        );
        // A delete does not write the state collections.
        assertWriteIsOneClosedTransaction(encrypted, result, "delete", {
            writesStateCollections: false,
        });
    });
});
