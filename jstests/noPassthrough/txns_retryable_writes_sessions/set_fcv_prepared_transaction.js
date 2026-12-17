/**
 * Tests running the setFeatureCompatibilityVersion command concurrently with a prepared
 * transaction. Specifically, runs the setFCV right before the TransactionCoordinator writes the
 * commit decision.
 *
 * @tags: [
 *   requires_sharding,
 * ]
 */
import {configureFailPoint, kDefaultWaitForFailPointTimeout} from "jstests/libs/fail_point_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";

assert.neq(latestFCV, lastLTSFCV, "The downgrade requires distinct FCV endpoints");
const st = new ShardingTest({shards: 2});
const shard0Primary = st.rs0.getPrimary();
const shard1Primary = st.rs1.getPrimary();

function checkSteadyFCV(expectedFCV) {
    for (const primary of [st.configRS.getPrimary(), shard0Primary, shard1Primary]) {
        const adminDB = primary.getDB("admin");
        checkFCV(adminDB, expectedFCV);

        // checkFCV() does not check the phase field, which marks an unfinished transition.
        const fcvDoc = adminDB.system.version
            .find({_id: "featureCompatibilityVersion"})
            .limit(1)
            .readConcern("local")
            .next();
        assert(!fcvDoc.hasOwnProperty("phase"), "Expected a steady FCV document", {
            host: primary.host,
            expectedFCV,
            fcvDoc,
        });
    }
    jsTest.log.info("Verified steady FCV on the config server and both shards", {expectedFCV});
}

assert.commandWorked(st.s.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}));
checkSteadyFCV(latestFCV);

// Set up a sharded collection with two chunks:
// shard0: [MinKey, 0]
// shard1: [0, MaxKey]
const dbName = "testDb";
const collName = "testColl";
const ns = dbName + "." + collName;
assert.commandWorked(st.s.adminCommand({enableSharding: dbName}));
assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {x: 1}}));
assert.commandWorked(st.s.adminCommand({split: ns, middle: {x: 0}}));
assert.commandWorked(
    st.s.adminCommand({moveChunk: ns, find: {x: MinKey}, to: st.shard0.shardName}),
);
assert.commandWorked(st.s.adminCommand({moveChunk: ns, find: {x: 1}, to: st.shard1.shardName}));

function runTxn(mongosHost, dbName, collName, sessionId, txnNumberValue) {
    const mongosConn = new Mongo(mongosHost);
    jsTest.log(
        "Starting a cross-shard transaction with shard0 and shard1 as the participants " +
            "and shard0 as the coordinator shard",
    );
    const lsid = {id: UUID(sessionId)};
    const txnNumber = NumberLong(txnNumberValue);
    assert.commandWorked(
        mongosConn.getDB(dbName).runCommand({
            insert: collName,
            documents: [{x: -1}],
            lsid,
            txnNumber,
            startTransaction: true,
            autocommit: false,
        }),
    );
    assert.commandWorked(
        mongosConn.getDB(dbName).runCommand({
            insert: collName,
            documents: [{x: 1}],
            lsid,
            txnNumber,
            autocommit: false,
        }),
    );
    assert.commandWorked(
        mongosConn.adminCommand({commitTransaction: 1, lsid, txnNumber, autocommit: false}),
    );
    jsTest.log("Committed the cross-shard transaction");
}

function runSetFCV(mongoSHost) {
    const mongoSConn = new Mongo(mongoSHost);
    jsTest.log("Starting a setFCV command on " + mongoSHost);
    assert.commandWorked(
        mongoSConn.adminCommand({setFeatureCompatibilityVersion: lastLTSFCV, confirm: true}),
    );
    jsTest.log("Completed the setFCV command");
}

// Run a cross-shard transaction that has shard0 as the coordinator. Make the TransactionCoordinator
// thread hang right before the decision is written.
const sessionId = extractUUIDFromObject(UUID());
const txnNumber = 35;
const txnThread = new Thread(runTxn, st.s.host, dbName, collName, sessionId, txnNumber);
const setFCVThread = new Thread(runSetFCV, st.s.host);
let txnThreadStarted = false;
let setFCVThreadStarted = false;
const writeDecisionFp = configureFailPoint(shard0Primary, "hangBeforeWritingDecision");
try {
    txnThread.start();
    txnThreadStarted = true;
    assert.soon(
        () => {
            assert(
                !txnThread.hasFailed(),
                "Transaction failed before reaching the coordinator failpoint",
            );
            return writeDecisionFp.waitWithTimeout(1000);
        },
        "Expected the coordinator to reach hangBeforeWritingDecision",
        kDefaultWaitForFailPointTimeout,
    );

    // The failpoint also pauses an abort decision, so verify that both participants prepared.
    const preparedTxnFilter = {
        "lsid.id": UUID(sessionId),
        "transaction.parameters.txnNumber": NumberLong(txnNumber),
        "transaction.timePreparedMicros": {$exists: true},
    };
    for (const primary of [shard0Primary, shard1Primary]) {
        const preparedTransactions = primary
            .getDB("admin")
            .aggregate([
                {$currentOp: {allUsers: true, idleSessions: true}},
                {$match: preparedTxnFilter},
            ])
            .toArray();
        assert.eq(1, preparedTransactions.length, "Expected a prepared transaction on the shard", {
            host: primary.host,
            sessionId,
            txnNumber,
        });
    }
    jsTest.log.info("Verified that both shards prepared the transaction", {sessionId, txnNumber});

    setFCVThread.start();
    setFCVThreadStarted = true;
    const shard0Admin = shard0Primary.getDB("admin");
    const barrierWait = {host: shard0Primary.host, setFCVOpIds: [], pendingBarrierLocks: null};
    assert.soon(
        () => {
            assert(!setFCVThread.hasFailed(), "setFCV failed before waiting on the barrier");
            barrierWait.pendingBarrierLocks = null;
            barrierWait.setFCVOpIds = shard0Admin
                .aggregate([
                    {$currentOp: {allUsers: true}},
                    {
                        $match: {
                            "command.setFeatureCompatibilityVersion": lastLTSFCV,
                            waitingForLock: true,
                            opid: {$exists: true},
                        },
                    },
                ])
                .toArray()
                .map(({opid}) => opid);
            if (!barrierWait.setFCVOpIds.length) {
                return false;
            }

            // A setFCV that already holds the barrier might be waiting on a different lock.
            const {lockInfo} = assert.commandWorked(shard0Admin.runCommand({lockInfo: 1}));
            const barrier = lockInfo.find(({resourceId}) =>
                /:\s*Global\s*,[^,]+,\s*MultiDocumentTransactionsBarrier\s*\}$/.test(resourceId),
            );
            // null means the barrier was not found; [] means it had no pending requests.
            barrierWait.pendingBarrierLocks =
                barrier?.pending.map(({mode, clientInfo}) => ({
                    mode,
                    opid: clientInfo?.opid ?? null,
                })) ?? null;
            return barrierWait.pendingBarrierLocks?.some(
                ({mode, opid}) =>
                    mode === "S" && opid !== null && barrierWait.setFCVOpIds.includes(opid),
            );
        },
        "Expected the downgrade to have a pending S lock on MultiDocumentTransactionsBarrier on shard0",
        undefined,
        undefined,
        {},
        barrierWait,
    );
    jsTest.log.info("Verified that the downgrade is waiting on MultiDocumentTransactionsBarrier");
} finally {
    // The transaction should be able to commit with the barrier lock enqueued. Unpause the
    // coordinator before joining either thread, even if a check failed.
    writeDecisionFp.off();
    try {
        if (txnThreadStarted) {
            jsTest.log("Waiting for the cross-shard transaction to commit");
            txnThread.join();
        }
    } finally {
        if (setFCVThreadStarted) {
            jsTest.log("Waiting for setFCV command to complete");
            setFCVThread.join();
        }
    }
}

checkSteadyFCV(lastLTSFCV);
jsTest.log("Done");

st.stop();
