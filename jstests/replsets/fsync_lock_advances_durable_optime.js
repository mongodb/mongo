/**
 * fsyncLock must not leave durableOpTime behind lastWritten on a primary. Anything reported durable
 * must survive startup recovery.
 *
 * @tags: [
 *   requires_fsync,
 *   requires_replication,
 *   requires_persistence,
 *   requires_majority_read_concern,
 *   multiversion_incompatible,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("fsyncLock durable optime advancement", function () {
    let rst, primary, adminDB, testDB;
    const collName = "coll";

    before(function () {
        rst = new ReplSetTest({nodes: 1});
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();
        adminDB = primary.getDB("admin");
        testDB = primary.getDB(jsTestName());
    });

    after(function () {
        rst.stopSet();
    });

    it("bounds direct fsyncLock acquisition by the earlier deadline", function () {
        // An open write transaction holds Global IX, blocking the worker's Global S.
        const session = primary.startSession();
        try {
            session.startTransaction();
            const txnDB = session.getDatabase(testDB.getName());
            assert.commandWorked(txnDB.runCommand({insert: collName, documents: [{}]}));
            const acquisitionTimeout = {fsyncLockAcquisitionTimeoutMillis: NumberInt(100)};
            for (const timeout of [acquisitionTimeout, {maxTimeMS: 100}]) {
                assert.commandFailedWithCode(
                    adminDB.runCommand({fsync: 1, lock: true, ...timeout}),
                    ErrorCodes.LockTimeout,
                );
            }
        } finally {
            session.abortTransaction();
            session.endSession();
        }
    });

    it("advances durableOpTime and the advertised durability survives a restart", function () {
        // Pause periodic flushes. Insert until durableOpTime < writtenOpTime.
        assert.commandWorked(
            adminDB.runCommand({configureFailPoint: "pauseJournalFlusherThread", mode: "alwaysOn"}),
        );

        let insertCount = 0;
        let writeOpTime;
        assert.soon(
            () => {
                const insertRes = assert.commandWorked(
                    testDB.runCommand({
                        insert: collName,
                        documents: [{x: insertCount}],
                        writeConcern: {w: 1, j: false},
                    }),
                );
                ++insertCount;
                writeOpTime = insertRes.operationTime;

                const stRes = assert.commandWorked(adminDB.runCommand({replSetGetStatus: 1}));
                return bsonWoCompare(stRes.optimes.durableOpTime, stRes.optimes.writtenOpTime) < 0;
            },
            "durableOpTime did not fall behind writtenOpTime after pausing JournalFlusher",
            10000,
        );
        jsTest.log.info("Inserted with the durability gap open", {insertCount, writeOpTime});

        assert.commandWorked(adminDB.runCommand({fsync: 1, lock: true}));

        let stillLocked = true;
        let durableOpTime;
        try {
            const status = assert.commandWorked(adminDB.runCommand({replSetGetStatus: 1}));
            durableOpTime = status.optimes.durableOpTime;
            jsTest.log.info("optimes after fsyncLock", {
                writtenOpTime: status.optimes.writtenOpTime,
                durableOpTime: durableOpTime,
                lastCommittedOpTime: status.optimes.lastCommittedOpTime,
            });

            assert(
                bsonWoCompare(durableOpTime.ts, writeOpTime) >= 0,
                "durableOpTime must be >= writeOpTime after fsyncLock",
                {durableOpTime, writeOpTime},
            );
            assert(
                bsonWoCompare(status.optimes.lastCommittedOpTime.ts, writeOpTime) >= 0,
                "lastCommittedOpTime must be >= writeOpTime after fsyncLock",
                {lastCommittedOpTime: status.optimes.lastCommittedOpTime, writeOpTime},
            );

            // The snapshot read must return while locked. maxTimeMS makes a hang fail.
            jsTest.log.info("Issuing snapshot find", {afterClusterTime: writeOpTime});
            assert.commandWorked(
                testDB.runCommand({
                    find: collName,
                    readConcern: {level: "snapshot", afterClusterTime: writeOpTime},
                    maxTimeMS: 60000,
                }),
            );

            // Kill while still locked. Recovery must preserve everything claimed durable.
            rst.stop(0, 9, {allowedExitCode: MongoRunner.EXIT_SIGKILL}, {forRestart: true});
            stillLocked = false;
        } finally {
            if (stillLocked) {
                assert.commandWorked(
                    adminDB.runCommand({
                        configureFailPoint: "pauseJournalFlusherThread",
                        mode: "off",
                    }),
                );
                assert.commandWorked(adminDB.runCommand({fsyncUnlock: 1}));
            }
        }

        rst.start(0, undefined, true /* restart */);

        primary = rst.getPrimary();
        adminDB = primary.getDB("admin");
        testDB = primary.getDB(jsTestName());

        const durableEntry = adminDB.getSiblingDB("local").oplog.rs.findOne({ts: durableOpTime.ts});
        assert(durableEntry, "startup recovery truncated the oplog entry reported as durable", {
            durableOpTime,
        });
        assert.eq(
            insertCount,
            testDB[collName].find().itcount(),
            "documents acknowledged before fsyncLock were lost across restart",
        );
    });
});
