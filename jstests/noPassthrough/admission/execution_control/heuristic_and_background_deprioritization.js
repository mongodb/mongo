/**
 * Tests execution control deprioritization mechanisms including:
 *      - Heuristic deprioritization for long-running user operations.
 *      - Background task deprioritization for index builds.
 *      - Background task deprioritization for TTL deletions.
 *      - Background task deprioritization for range deletions in sharded clusters.
 *
 * @tags: [
 *   # The test deploys replica sets with execution control concurrency adjustment configured by
 *   # each test case, which should not be overwritten and expect to have 'throughputProbing' as
 *   # default.
 *   incompatible_with_execution_control_with_prioritization,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getWinningPlanFromExplain, isCollscan, isIxscan} from "jstests/libs/query/analyze_plan.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    generateRandomString,
    getLowPriorityReadCount,
    getLowPriorityWriteCount,
    getSlowQueryLogAttrs,
    holdTicketsAfterAcquisition,
    insertTestDocuments,
    setBackgroundTaskDeprioritization,
    setHeuristicDeprioritization,
} from "jstests/noPassthrough/admission/execution_control/libs/execution_control_helper.js";
import {IndexBuildTest} from "jstests/noPassthrough/libs/index_builds/index_build.js";

describe("Execution control deprioritization mechanisms", function () {
    const kNumDocs = 1000;

    describe("Heuristic deprioritization for long-running operations", function () {
        // Operations tagged with this comment hold each ticket for longer than the yield period, so
        // every one of their admissions counts towards the deprioritization threshold.
        const kComment = jsTestName() + "_heuristic";
        const kDeprioritizationThreshold = 3;
        let replTest, primary, db, coll, holdTicketsFp;

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        // Give each operation several admissions: queries yield (and so release
                        // their ticket) frequently, and inserts are split into many batches.
                        internalQueryExecYieldIterations: 50,
                        internalInsertMaxBatchSize: 50,
                        internalQueryExecYieldPeriodMS: 5,
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicNumAdmissionsDeprioritizeThreshold:
                            kDeprioritizationThreshold,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            primary = replTest.getPrimary();
            db = primary.getDB(jsTestName());
            coll = db.coll;

            insertTestDocuments(coll, kNumDocs, {
                payloadSize: 256,
                includeRandomString: true,
                randomStringLength: 100,
            });

            assert.commandWorked(coll.createIndex({payload: 1}));
            assert.commandWorked(coll.createIndex({randomStr: 1}));

            holdTicketsFp = holdTicketsAfterAcquisition(primary, {
                holdTimeMS: 10,
                comment: kComment,
            });
        });

        after(function () {
            holdTicketsFp.off();
            replTest.stopSet();
        });

        it("should deprioritize unbounded forward collection scans", function () {
            const before = getLowPriorityReadCount(primary);
            const explain = coll.find().hint({$natural: 1}).explain();
            assert(isCollscan(db, getWinningPlanFromExplain(explain)));

            assert.eq(kNumDocs, coll.find().hint({$natural: 1}).comment(kComment).itcount());
            assert.gt(getLowPriorityReadCount(primary), before);
        });

        it("should deprioritize unbounded backward collection scans", function () {
            const before = getLowPriorityReadCount(primary);
            const explain = coll.find().hint({$natural: -1}).explain();
            assert(isCollscan(db, getWinningPlanFromExplain(explain)));

            assert.eq(kNumDocs, coll.find().hint({$natural: -1}).comment(kComment).itcount());
            assert.gt(getLowPriorityReadCount(primary), before);
        });

        it("should deprioritize unbounded index scans", function () {
            const before = getLowPriorityReadCount(primary);
            const query = {payload: {$gte: ""}};
            const explain = coll.find(query).sort({payload: 1}).explain();
            assert(isIxscan(db, getWinningPlanFromExplain(explain)));

            assert.eq(kNumDocs, coll.find(query).sort({payload: 1}).comment(kComment).itcount());
            assert.gt(getLowPriorityReadCount(primary), before);
        });

        it("should deprioritize long-running regex on collection scans", function () {
            const before = getLowPriorityReadCount(primary);
            const query = {randomStr: {$regex: "a.*b.*c.*d"}};
            const explain = coll.find(query).hint({$natural: 1}).explain();
            assert(isCollscan(db, getWinningPlanFromExplain(explain)));

            coll.find(query).hint({$natural: 1}).comment(kComment).itcount();
            assert.gt(getLowPriorityReadCount(primary), before);
        });

        it("should deprioritize long-running regex on index scans", function () {
            const before = getLowPriorityReadCount(primary);
            const query = {randomStr: {$regex: "a.*b.*c.*d"}};
            const explain = coll.find(query).explain();
            assert(isIxscan(db, getWinningPlanFromExplain(explain)));

            coll.find(query).comment(kComment).itcount();
            assert.gt(getLowPriorityReadCount(primary), before);
        });

        it("should NOT deprioritize multi-document transactions", function () {
            // Even though this transaction contains an operation that would normally be
            // deprioritized (an unbounded collection scan), the transaction itself should run with
            // normal priority.
            const before = getLowPriorityReadCount(primary);

            const session = db.getMongo().startSession();
            const sessionColl = session.getDatabase(db.getName()).getCollection(coll.getName());

            session.startTransaction();
            // Perform an unbounded collection scan within the transaction.
            assert.eq(kNumDocs, sessionColl.find().hint({$natural: 1}).comment(kComment).itcount());
            assert.commandWorked(session.commitTransaction_forTesting());
            session.endSession();

            assert.eq(getLowPriorityReadCount(primary), before);
        });

        it("should NOT deprioritize queries with many short admissions", function () {
            const kShortAdmissionsComment = jsTestName() + "_shortAdmissions";
            // Increase the yield period so that all yields occur due to iteration count and thus are
            // considered short, even on slow machines.
            assert.commandWorked(
                primary.adminCommand({setParameter: 1, internalQueryExecYieldPeriodMS: 1000}),
            );
            assert.commandWorked(
                db.setProfilingLevel(0, {filter: {"command.comment": kShortAdmissionsComment}}),
            );
            try {
                const before = getLowPriorityReadCount(primary);
                // Return every document in the first batch, so the whole scan runs in one operation.
                assert.eq(
                    kNumDocs,
                    coll
                        .find()
                        .hint({$natural: 1})
                        .batchSize(kNumDocs)
                        .comment(kShortAdmissionsComment)
                        .itcount(),
                );
                assert.eq(getLowPriorityReadCount(primary), before);

                const attr = getSlowQueryLogAttrs(primary, {
                    commandName: "find",
                    comment: kShortAdmissionsComment,
                });
                // Assert that we had enough admissions to exceed the deprioritization threshold,
                // but the operation was not deprioritized since none of them were long.
                assert.gt(
                    attr.queues.execution.admissions,
                    kDeprioritizationThreshold,
                    "too few admissions",
                    {attr},
                );
                assert.eq(attr.priorityLowered, false, "find was deprioritized", {attr});
            } finally {
                assert.commandWorked(db.setProfilingLevel(0, {filter: "unset"}));
                assert.commandWorked(
                    primary.adminCommand({setParameter: 1, internalQueryExecYieldPeriodMS: 5}),
                );
            }
        });

        it("should deprioritize multi-inserts", function () {
            const before = getLowPriorityWriteCount(primary);

            // Create a large batch of documents to insert.
            const batchSize = 1000;
            const docs = [];
            for (let i = kNumDocs; i < kNumDocs + batchSize; i++) {
                docs.push({_id: i, payload: "x".repeat(512), randomStr: generateRandomString(100)});
            }

            // Perform multi-inserts which should be deprioritized due to their size.
            assert.commandWorked(
                db.runCommand({insert: coll.getName(), documents: docs, comment: kComment}),
            );

            assert.gt(getLowPriorityWriteCount(primary), before);
        });

        it("should deprioritize multi-updates", function () {
            const before = getLowPriorityWriteCount(primary);

            const result = assert.commandWorked(
                db.runCommand({
                    update: coll.getName(),
                    updates: [
                        {q: {payload: {$exists: true}}, u: {$set: {updated: true}}, multi: true},
                    ],
                    comment: kComment,
                }),
            );
            assert.gt(result.nModified, 100);

            assert.gt(getLowPriorityWriteCount(primary), before);
        });

        it("should deprioritize bulk writes", function () {
            const before = getLowPriorityWriteCount(primary);

            // Create a bulk write operation with mixed operations.
            const ops = [];

            // Add some inserts.
            const startId = kNumDocs + 1000;
            for (let i = startId; i < startId + 200; i++) {
                ops.push({
                    insert: 0,
                    document: {_id: i, bulkInsert: true, payload: "y".repeat(256)},
                });
            }

            // Add some updates.
            ops.push({
                update: 0,
                filter: {payload: {$regex: /^x/}},
                updateMods: {$set: {bulkUpdated: true}},
                multi: true,
            });

            // Add some deletes.
            ops.push({delete: 0, filter: {_id: {$gte: kNumDocs - 50, $lt: kNumDocs}}, multi: true});

            // Execute the bulk write.
            const res = assert.commandWorked(
                db.adminCommand({
                    bulkWrite: 1,
                    ops,
                    nsInfo: [{ns: coll.getFullName()}],
                    ordered: false,
                    comment: kComment,
                }),
            );
            assert.eq(res.nErrors, 0, "bulkWrite had per-operation errors", {res});

            assert.gt(getLowPriorityWriteCount(primary), before);
        });

        it("should deprioritize multi-deletes", function () {
            const before = getLowPriorityWriteCount(primary);

            // Insert some documents to delete.
            const docsToDelete = [];
            for (let i = 0; i < 100; i++) {
                docsToDelete.push({_id: `delete_${i}`, toDelete: true, payload: "z".repeat(128)});
            }
            assert.commandWorked(coll.insertMany(docsToDelete));

            const deleteResult = assert.commandWorked(
                db.runCommand({
                    delete: coll.getName(),
                    deletes: [{q: {toDelete: true}, limit: 0}],
                    comment: kComment,
                }),
            );
            assert.gt(deleteResult.n, 50);

            assert.gt(getLowPriorityWriteCount(primary), before);
        });
    });

    describe("Background task deprioritization for index builds", function () {
        let replTest, primary, secondary, db, coll, secondaryDB;

        before(function () {
            replTest = new ReplSetTest({
                nodes: 2,
                nodeOptions: {
                    setParameter: {
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicDeprioritization: false,
                        internalQueryExecYieldIterations: 50,
                        internalQueryExecYieldPeriodMS: 5,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            primary = replTest.getPrimary();
            secondary = replTest.getSecondary();
            db = primary.getDB(jsTestName());
            coll = db.coll;
            secondaryDB = secondary.getDB(jsTestName());

            insertTestDocuments(coll, kNumDocs, {
                payloadSize: 1024,
                docGenerator: (i, payload) => ({
                    _id: i,
                    x: `value_${i}`,
                    y: `field_${i}_${"z".repeat(100)}`,
                    payload: payload,
                }),
            });
        });

        after(function () {
            replTest.stopSet();
        });

        it("should use low priority for index builds when deprioritization is enabled", function () {
            const primaryBefore = getLowPriorityWriteCount(primary);
            const secondaryBefore = getLowPriorityWriteCount(secondary);

            // Build the index. This command blocks until the index is ready on the primary.
            assert.commandWorked(coll.createIndex({x: 1}));

            // Wait for the index build to complete on the secondary.
            IndexBuildTest.waitForIndexBuildToStop(secondaryDB);

            assert.gt(getLowPriorityWriteCount(primary), primaryBefore);
            assert.gt(getLowPriorityWriteCount(secondary), secondaryBefore);
        });

        it("should use normal priority for index builds when deprioritization is disabled", function () {
            setBackgroundTaskDeprioritization(primary, false);
            setBackgroundTaskDeprioritization(secondary, false);
            setHeuristicDeprioritization(primary, true);
            setHeuristicDeprioritization(secondary, true);

            const primaryBefore = getLowPriorityWriteCount(primary);
            const secondaryBefore = getLowPriorityWriteCount(secondary);

            // Build a heavy compound index on multiple fields. With 1000 documents,
            // internalQueryExecYieldIterations=50, and every background admission held for longer
            // than the yield period, this would definitely trigger heuristic deprioritization if it
            // weren't a background task.
            const holdFps = [primary, secondary].map((node) =>
                holdTicketsAfterAcquisition(node, {holdTimeMS: 10, backgroundTasksOnly: true}),
            );
            try {
                assert.commandWorked(coll.createIndex({x: 1, y: 1, payload: 1, _id: 1}));
                IndexBuildTest.waitForIndexBuildToStop(secondaryDB);
            } finally {
                holdFps.forEach((fp) => fp.off());
            }

            // Allow a small delta for unrelated operations, such as those within createIndexes, that
            // the heuristic may deprioritize on their own. The key assertion is that the index build
            // work, which would otherwise produce well over this many low priority admissions, is
            // protected.
            const maxAllowedDelta = 10;
            const primaryDelta = getLowPriorityWriteCount(primary) - primaryBefore;
            const secondaryDelta = getLowPriorityWriteCount(secondary) - secondaryBefore;

            assert.lte(
                primaryDelta,
                maxAllowedDelta,
                `Primary delta ${primaryDelta} exceeds max ${maxAllowedDelta}. ` +
                    "Index build appears to not be protected from heuristic deprioritization.",
            );
            assert.lte(
                secondaryDelta,
                maxAllowedDelta,
                `Secondary delta ${secondaryDelta} exceeds max ${maxAllowedDelta}. ` +
                    "Index build appears to not be protected from heuristic deprioritization.",
            );
        });
    });

    describe("Background task deprioritization for TTL deletions", function () {
        let replTest, primary, db, coll;

        before(function () {
            replTest = new ReplSetTest({
                nodes: 1,
                nodeOptions: {
                    setParameter: {
                        ttlMonitorSleepSecs: 1,
                        ttlMonitorEnabled: false,
                        executionControlDeprioritizationGate: true,
                        executionControlHeuristicDeprioritization: false,
                        internalQueryExecYieldIterations: 50,
                        internalQueryExecYieldPeriodMS: 5,
                        ttlMonitorBackgroundOperation: true,
                    },
                },
            });
            replTest.startSet();
            replTest.initiate();
            primary = replTest.getPrimary();
            db = primary.getDB(jsTestName());
            coll = db.coll;

            // Create a TTL index to expire documents after 0 seconds.
            assert.commandWorked(coll.createIndex({expireAt: 1}, {expireAfterSeconds: 0}));
        });

        after(function () {
            replTest.stopSet();
        });

        /**
         * Inserts a specified number of expired documents into the collection.
         */
        function insertExpiredDocs(numDocs, startId = 0) {
            const pastDate = new Date(Date.now() - 5000);
            insertTestDocuments(coll, numDocs, {
                startId,
                payloadSize: 1024,
                docGenerator: (id, payload) => ({
                    _id: id,
                    expireAt: pastDate,
                    payload: payload,
                    extraField: "x".repeat(512),
                }),
            });
        }

        /**
         * Waits for the TTL monitor to clear all documents from the collection.
         */
        function waitForTTLDeletion() {
            assert.soon(
                () => coll.countDocuments({}) === 0,
                "TTL monitor did not delete documents",
                60 * 1000 /* 60 seconds */,
            );
        }

        function enableTTLMonitor(enabled) {
            assert.commandWorked(
                primary.adminCommand({setParameter: 1, ttlMonitorEnabled: enabled}),
            );
        }

        it("should use low priority for TTL deletions when deprioritization is enabled", function () {
            insertExpiredDocs(kNumDocs, 0);
            const before = getLowPriorityWriteCount(primary);

            enableTTLMonitor(true);
            waitForTTLDeletion();
            enableTTLMonitor(false);

            assert.gt(getLowPriorityWriteCount(primary), before);
        });

        it("should use normal priority for TTL deletions when deprioritization is disabled", function () {
            setBackgroundTaskDeprioritization(primary, false);
            setHeuristicDeprioritization(primary, true);

            insertExpiredDocs(kNumDocs, kNumDocs);
            const before = getLowPriorityWriteCount(primary);

            // Hold every background admission for longer than the yield period, so the TTL
            // deletions would be deprioritized by the heuristic if they weren't a background task.
            const holdFp = holdTicketsAfterAcquisition(primary, {
                holdTimeMS: 10,
                backgroundTasksOnly: true,
            });
            try {
                enableTTLMonitor(true);
                waitForTTLDeletion();
            } finally {
                holdFp.off();
            }

            // Allow a small delta for unrelated operations that the heuristic may deprioritize on
            // their own. The key assertion is that the TTL deletion work, which would otherwise
            // produce well over this many low priority admissions, is protected.
            const maxAllowedDelta = 10;
            const delta = getLowPriorityWriteCount(primary) - before;

            assert.lte(
                delta,
                maxAllowedDelta,
                `Delta ${delta} exceeds max ${maxAllowedDelta}. ` +
                    "TTL deletion appears to not be protected from heuristic deprioritization.",
            );
        });
    });

    describe("Background task deprioritization for range deletions", function () {
        let st, donor, recipient, dbName, coll, ns;

        before(function () {
            st = new ShardingTest({
                shards: 2,
                other: {
                    rsOptions: {
                        setParameter: {
                            executionControlDeprioritizationGate: true,
                            executionControlHeuristicDeprioritization: false,
                            internalQueryExecYieldIterations: 50,
                            internalQueryExecYieldPeriodMS: 5,
                        },
                    },
                },
            });

            dbName = jsTestName();
            coll = st.s.getDB(dbName).coll;
            ns = coll.getFullName();

            assert.commandWorked(
                st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
            );
            assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));

            insertTestDocuments(coll, kNumDocs, {
                payloadSize: 1024,
                docGenerator: (i, payload) => ({
                    _id: i,
                    payload: payload,
                    extraField: "y".repeat(512),
                }),
            });

            assert.commandWorked(st.s.adminCommand({split: ns, middle: {_id: kNumDocs / 2}}));

            donor = st.shard0;
            recipient = st.shard1;
        });

        after(function () {
            st.stop();
        });

        it("should use low priority for range deletions when deprioritization is enabled", function () {
            const donorBefore = getLowPriorityWriteCount(donor);
            assert.commandWorked(
                st.s.adminCommand({
                    moveChunk: ns,
                    find: {_id: 0},
                    to: recipient.shardName,
                    _waitForDelete: true,
                }),
            );

            assert.gt(getLowPriorityWriteCount(donor), donorBefore);
        });

        it("should use normal priority for range deletions when deprioritization is disabled", function () {
            assert.commandWorked(
                recipient.adminCommand({setParameter: 1, disableResumableRangeDeleter: true}),
            );

            assert.commandWorked(
                st.s.adminCommand({
                    moveChunk: ns,
                    find: {_id: 0},
                    to: donor.shardName,
                    _waitForDelete: false,
                }),
            );

            setBackgroundTaskDeprioritization(recipient, false);
            setHeuristicDeprioritization(recipient, true);

            const recipientBefore = getLowPriorityWriteCount(recipient);

            // Hold every background admission for longer than the yield period, so the range
            // deletion would be deprioritized by the heuristic if it weren't a background task.
            const holdFp = holdTicketsAfterAcquisition(recipient, {
                holdTimeMS: 10,
                backgroundTasksOnly: true,
            });
            try {
                assert.commandWorked(
                    recipient.adminCommand({setParameter: 1, disableResumableRangeDeleter: false}),
                );

                const recipientDB = recipient.getDB(dbName);
                assert.soon(
                    () => recipientDB.coll.countDocuments({}) === 0,
                    "Range deletion did not complete on recipient",
                    60 * 1000 /* 60 seconds */,
                );
            } finally {
                holdFp.off();
            }

            // Allow a small delta for unrelated operations that the heuristic may deprioritize on
            // their own. The key assertion is that the range deletion work, which would otherwise
            // produce well over this many low priority admissions, is protected.
            const maxAllowedDelta = 10;
            const delta = getLowPriorityWriteCount(recipient) - recipientBefore;

            assert.lte(
                delta,
                maxAllowedDelta,
                `Delta ${delta} exceeds max ${maxAllowedDelta}. ` +
                    "Range deletion appears to not be protected from heuristic deprioritization.",
            );
        });
    });
});
