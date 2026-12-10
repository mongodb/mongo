/**
 * Tests that a donor shard durably records a migration's state, inserts pending entries into its
 * own and the recipient's config.rangeDeletions, and informs itself and the recipient of the
 * migration's outcome by updating or deleting its own and the recipient's config.rangeDeletions
 * entries for the migration.
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {ShardVersioningUtil} from "jstests/sharding/libs/shard_versioning_util.js";
import {setAllowChunkOperationsOnConfigsvr} from "jstests/sharding/libs/set_allow_chunk_operations_util.js";

function is81orAbove() {
    // Requires all primary shard nodes to be running the fcvRequired version.
    let isFcvGreater = true;
    st.forEachConnection(function (conn) {
        const fcvDoc = conn.adminCommand({getParameter: 1, featureCompatibilityVersion: 1});
        if (MongoRunner.compareBinVersions(fcvDoc.featureCompatibilityVersion.version, "8.1") < 0) {
            isFcvGreater = false;
        }
    });
    return isFcvGreater;
}

function getNewNs(dbName) {
    if (typeof getNewNs.counter == "undefined") {
        getNewNs.counter = 0;
    }
    getNewNs.counter++;
    const collName = "ns" + getNewNs.counter;
    return [collName, dbName + "." + collName];
}

const dbName = "test";

var st = new ShardingTest({shards: 2});

assert.commandWorked(
    st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
);

const usesMoveRangeCoordinatorPath = FeatureFlagUtil.isPresentAndEnabled(
    st.s.getDB("admin"),
    "AuthoritativeShardsDDL",
);

function getCollectionUuidAndEpoch(ns) {
    const collectionDoc = st.s.getDB("config").getCollection("collections").findOne({_id: ns});
    assert.neq(null, collectionDoc);
    assert.neq(null, collectionDoc.uuid);
    assert.neq(null, collectionDoc.lastmodEpoch);
    return [collectionDoc.uuid, collectionDoc.lastmodEpoch];
}

function assertHasMigrationCoordinatorDoc({conn, ns, uuid, epoch}) {
    const query = {
        nss: ns,
        collectionUuid: uuid,
        donorShardId: st.shard0.shardName,
        recipientShardId: st.shard1.shardName,
        "range.min._id": MinKey,
        "range.max._id": MaxKey,
        $or: [
            {"preMigrationChunkVersion.0": Timestamp(1, 0)},
            {"preMigrationChunkVersion.1": epoch},
            {"preMigrationChunkVersion.v": Timestamp(1, 0)},
            {"preMigrationChunkVersion.e": epoch},
        ],
    };
    assert.neq(
        null,
        conn.getDB("config").getCollection("migrationCoordinators").findOne(query),
        "did not find document matching query " +
            tojson(query) +
            ", contents of config.migrationCoordinators on " +
            conn +
            ": " +
            tojson(conn.getDB("config").getCollection("migrationCoordinators").find().toArray()),
    );
}

function assertEventuallyDoesNotHaveMigrationCoordinatorDoc(conn) {
    assert.soon(() => {
        return 0 == conn.getDB("config").getCollection("migrationCoordinators").find().itcount();
    });
}

function assertHasRangeDeletionDoc({
    conn,
    pending,
    whenToClean,
    ns,
    uuid,
    processing,
    preMigrationShardVersion,
}) {
    const query = {
        nss: ns,
        collectionUuid: uuid,
        donorShardId: st.shard0.shardName,
        "range.min._id": MinKey,
        "range.max._id": MaxKey,
        whenToClean: whenToClean,
    };

    const doc = conn.getDB("config").getCollection("rangeDeletions").findOne(query);
    assert.neq(
        null,
        doc,
        "did not find document matching query " +
            tojson(query) +
            ", contents of config.rangeDeletions on " +
            conn +
            ": " +
            tojson(conn.getDB("config").getCollection("rangeDeletions").find().toArray()),
    );
    if (pending) {
        assert.eq(
            pending,
            doc.pending,
            "Unexpected value on `pending` field. Range deletion doc found: " + tojson(doc),
        );
    } else {
        assert(
            !doc.hasOwnProperty("pending"),
            "Field `pending` was not expected to be present. Range deletion doc found: " +
                tojson(doc),
        );
    }
    if (processing) {
        assert.eq(
            processing,
            doc.processing,
            "Unexpected value on `processing` field. Range deletion doc found: " + tojson(doc),
        );
    } else {
        assert(
            !doc.hasOwnProperty("processing"),
            "Field `processing` was not expected to be present. Range deletion doc found: " +
                tojson(doc),
        );
    }
    if (is81orAbove()) {
        assert.eq(
            preMigrationShardVersion,
            doc.preMigrationShardVersion,
            "Unexpected value on `preMigrationShardVersion` field. Range deletion doc found: " +
                tojson(doc),
        );
    }
}

function assertEventuallyDoesNotHaveRangeDeletionDoc(conn) {
    assert.soon(() => {
        return 0 == conn.getDB("config").getCollection("rangeDeletions").find().itcount();
    });
}

const allMoveRangeCoordinatorPhases = [
    "migrate",
    "enterCriticalSection",
    "globalCatalogCommit",
    "postGlobalCatalogCommit",
    "shardCatalogCommit",
    "finalizeMigration",
];

function getMigrationTerminationInfo(conn, ns) {
    let info = null;
    assert.soon(() => {
        const messages = checkLog.getFilteredLogMessages(conn, 12960100, {namespace: ns});
        if (!messages || messages.length === 0) {
            return false;
        }
        info = messages[messages.length - 1].attr.info;
        return true;
    }, "Could not find the migration termination log for " + ns);
    return info;
}

function getMigrationTerminationInfos(conn, ns, expectedCount) {
    let infos = [];
    assert.soon(
        () => {
            const messages = checkLog.getFilteredLogMessages(conn, 12960100, {namespace: ns});
            infos = (messages || []).map((message) => message.attr.info);
            return infos.length >= expectedCount;
        },
        "Could not find " + expectedCount + " migration termination logs for " + ns,
    );
    return infos;
}

(() => {
    const [collName, ns] = getNewNs(dbName);
    jsTest.log("Test end-to-end migration when migration commit succeeds, ns is " + ns);

    // Insert some docs into the collection.
    const numDocs = 1000;
    let bulk = st.s.getDB(dbName).getCollection(collName).initializeUnorderedBulkOp();
    for (let i = 0; i < numDocs; i++) {
        bulk.insert({_id: i});
    }
    assert.commandWorked(bulk.execute());

    // Shard the collection.
    assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
    const [uuid, epoch] = getCollectionUuidAndEpoch(ns);
    const preMigrationShardVersion = ShardVersioningUtil.getShardVersion(
        st.shard0,
        ns,
        true /* waitForRefresh */,
    );

    // Run the moveChunk asynchronously, pausing during cloning to allow the test to make
    // assertions.
    let step4Failpoint = configureFailPoint(st.shard0, "moveChunkHangAtStep4");
    const awaitResult = startParallelShell(
        funWithArgs(
            function (ns, toShardName) {
                assert.commandWorked(
                    db.adminCommand({moveChunk: ns, find: {_id: 0}, to: toShardName}),
                );
            },
            ns,
            st.shard1.shardName,
        ),
        st.s.port,
    );

    // Assert that the durable state for coordinating the migration was written correctly.
    step4Failpoint.wait();
    assertHasMigrationCoordinatorDoc({conn: st.shard0, ns, uuid, epoch});
    assertHasRangeDeletionDoc({
        conn: st.shard0,
        pending: true,
        whenToClean: "delayed",
        ns,
        uuid,
        processing: false,
        preMigrationShardVersion,
    });
    assertHasRangeDeletionDoc({
        conn: st.shard1,
        pending: true,
        whenToClean: "now",
        ns,
        uuid,
        processing: false,
        preMigrationShardVersion: ShardVersioningUtil.kIgnoredShardVersion,
    });
    step4Failpoint.off();

    // Allow the moveChunk to finish.
    awaitResult();

    // Donor shard eventually cleans up the orphans.
    assert.soon(function () {
        return st.shard0.getDB(dbName).getCollection(collName).count() === 0;
    });
    assert.eq(numDocs, st.s.getDB(dbName).getCollection(collName).find().itcount());

    // The durable state for coordinating the migration is eventually cleaned up.
    assertEventuallyDoesNotHaveMigrationCoordinatorDoc(st.shard0);
    assertEventuallyDoesNotHaveRangeDeletionDoc(st.shard0);
    assertEventuallyDoesNotHaveRangeDeletionDoc(st.shard1);

    if (usesMoveRangeCoordinatorPath) {
        const info = getMigrationTerminationInfo(st.shard0, ns);
        assert.eq("success", info.status, tojson(info));
        assert.eq(ns, info.namespace, tojson(info));
        assert(info.hasOwnProperty("min"), tojson(info));
        assert(info.hasOwnProperty("max"), tojson(info));
        assert(!info.hasOwnProperty("failedPhase"), tojson(info));
        assert.eq(false, info.lastPrimary.recoveredFromDisk, tojson(info));
        assert.eq(
            allMoveRangeCoordinatorPhases,
            Object.keys(info.lastPrimary.phasesMillis),
            tojson(info),
        );
        assert.eq(numDocs, info.lastPrimary.clone.docsCloned, tojson(info));
        assert(info.lastPrimary.hasOwnProperty("xferMods"), tojson(info));
        assert(info.lastPrimary.hasOwnProperty("sessionOplogEntries"), tojson(info));
    }
})();

(() => {
    const [collName, ns] = getNewNs(dbName);
    jsTest.log(
        "Test end-to-end migration when migration commit fails due to StaleConfig, ns is " + ns,
    );

    // Insert some docs into the collection.
    const numDocs = 1000;
    let bulk = st.s.getDB(dbName).getCollection(collName).initializeUnorderedBulkOp();
    for (let i = 0; i < numDocs; i++) {
        bulk.insert({_id: i});
    }
    assert.commandWorked(bulk.execute());

    // Shard the collection.
    assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
    const [uuid, epoch] = getCollectionUuidAndEpoch(ns);
    const preMigrationShardVersion = ShardVersioningUtil.getShardVersion(
        st.shard0,
        ns,
        true /* waitForRefresh */,
    );

    // Make the migration commit fail on the config server. The authoritative path only aborts the
    // commit for an error that proves the commit did not take effect: disallowing chunk operations
    // makes the commit fail with ConflictingOperationInProgress. The legacy path infers the abort
    // from placement, so a forced version error (StaleEpoch) is enough.
    let migrationCommitVersionErrorFailpoint;
    if (usesMoveRangeCoordinatorPath) {
        setAllowChunkOperationsOnConfigsvr(st, ns, false);
    } else {
        migrationCommitVersionErrorFailpoint = configureFailPoint(
            st.configRS.getPrimary(),
            "migrationCommitVersionError",
        );
    }

    // Run the moveChunk asynchronously, pausing during cloning to allow the test to make
    // assertions.
    let step4Failpoint = configureFailPoint(st.shard0, "moveChunkHangAtStep4");
    let step5Failpoint = configureFailPoint(st.shard0, "moveChunkHangAtStep5");
    const expectedMigrationCommitFailureCodes = usesMoveRangeCoordinatorPath
        ? [ErrorCodes.ConflictingOperationInProgress]
        : [ErrorCodes.StaleEpoch];
    const awaitResult = startParallelShell(
        funWithArgs(
            function (ns, toShardName, expectedMigrationCommitFailureCodes) {
                assert.commandFailedWithCode(
                    db.adminCommand({moveChunk: ns, find: {_id: 0}, to: toShardName}),
                    expectedMigrationCommitFailureCodes,
                );
            },
            ns,
            st.shard1.shardName,
            expectedMigrationCommitFailureCodes,
        ),
        st.s.port,
    );

    // Assert that the durable state for coordinating the migration was written correctly.
    step4Failpoint.wait();
    assertHasMigrationCoordinatorDoc({conn: st.shard0, ns, uuid, epoch});
    assertHasRangeDeletionDoc({
        conn: st.shard0,
        pending: true,
        whenToClean: "delayed",
        ns,
        uuid,
        processing: false,
        preMigrationShardVersion,
    });
    assertHasRangeDeletionDoc({
        conn: st.shard1,
        pending: true,
        whenToClean: "now",
        ns,
        uuid,
        processing: false,
        preMigrationShardVersion: ShardVersioningUtil.kIgnoredShardVersion,
    });
    step4Failpoint.off();

    // Assert that the recipient has 'numDocs' orphans.
    step5Failpoint.wait();
    assert.eq(numDocs, st.shard1.getDB(dbName).getCollection(collName).count());
    step5Failpoint.off();

    // Allow the moveChunk to finish.
    awaitResult();

    // Recipient shard eventually cleans up the orphans.
    assert.soon(function () {
        return st.shard1.getDB(dbName).getCollection(collName).count() === 0;
    });
    assert.eq(numDocs, st.s.getDB(dbName).getCollection(collName).find().itcount());

    // The durable state for coordinating the migration is eventually cleaned up.
    assertEventuallyDoesNotHaveMigrationCoordinatorDoc(st.shard0);
    assertEventuallyDoesNotHaveRangeDeletionDoc(st.shard0);
    assertEventuallyDoesNotHaveRangeDeletionDoc(st.shard1);

    if (usesMoveRangeCoordinatorPath) {
        const info = getMigrationTerminationInfo(st.shard0, ns);
        assert.eq("failed", info.status, tojson(info));
        assert.eq(ns, info.namespace, tojson(info));
        assert(info.hasOwnProperty("min"), tojson(info));
        assert(info.hasOwnProperty("max"), tojson(info));
        assert.eq("ConflictingOperationInProgress", info.errorCode, tojson(info));
        assert.neq("", info.errorMsg, tojson(info));
        assert.eq("globalCatalogCommit", info.failedPhase, tojson(info));
        assert.eq(false, info.lastPrimary.recoveredFromDisk, tojson(info));
        assert.eq(
            allMoveRangeCoordinatorPhases.slice(0, 3),
            Object.keys(info.lastPrimary.phasesMillis),
            tojson(info),
        );
        assert.eq(numDocs, info.lastPrimary.clone.docsCloned, tojson(info));
    }

    if (usesMoveRangeCoordinatorPath) {
        setAllowChunkOperationsOnConfigsvr(st, ns, true);
    } else {
        migrationCommitVersionErrorFailpoint.off();
    }
})();

// The authoritative MoveRangeCoordinator only aborts the commit for an error that proves the commit
// did not take effect (a missing recipient or disallowed chunk operations). A failed chunk update
// inside the commit transaction is not one of those, so the idempotent commit is retried rather than
// aborted, and this scenario only applies to the legacy path.
if (!usesMoveRangeCoordinatorPath) {
    (() => {
        const [collName, ns] = getNewNs(dbName);
        jsTest.log(
            "Test end-to-end migration when migration commit fails to due to invalid chunk query, ns is " +
                ns,
        );

        assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {x: 1}}));
        const invalidChunkQueryFailPoint = configureFailPoint(
            st.configRS.getPrimary(),
            "migrateCommitInvalidChunkQuery",
        );

        assert.commandFailedWithCode(
            st.s.adminCommand({moveChunk: ns, find: {x: MinKey}, to: st.shard1.shardName}),
            ErrorCodes.UpdateOperationFailed,
        );

        invalidChunkQueryFailPoint.off();
    })();
}

if (usesMoveRangeCoordinatorPath) {
    (() => {
        const [collName, ns] = getNewNs(dbName);
        jsTest.log(
            "Test repeated failed migrations of the same chunk log the same identity, ns is " + ns,
        );

        assert.commandWorked(st.s.getDB(dbName).getCollection(collName).insert({_id: 0}));
        assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));

        setAllowChunkOperationsOnConfigsvr(st, ns, false);
        for (let i = 0; i < 2; i++) {
            assert.commandFailedWithCode(
                st.s.adminCommand({moveChunk: ns, find: {_id: 0}, to: st.shard1.shardName}),
                ErrorCodes.ConflictingOperationInProgress,
            );
        }
        setAllowChunkOperationsOnConfigsvr(st, ns, true);

        const [first, second] = getMigrationTerminationInfos(st.shard0, ns, 2);
        assert.eq("failed", first.status, tojson(first));
        assert.eq("failed", second.status, tojson(second));
        assert.eq(ns, first.namespace, tojson(first));
        assert.eq(first.namespace, second.namespace, tojson([first, second]));
        assert(first.hasOwnProperty("min"), tojson(first));
        assert(first.hasOwnProperty("max"), tojson(first));
        assert.docEq(first.min, second.min);
        assert.docEq(first.max, second.max);
    })();
}

if (usesMoveRangeCoordinatorPath) {
    (() => {
        const [collName, ns] = getNewNs(dbName);
        jsTest.log("Test single-bound moveRange failures log the resolved range, ns is " + ns);

        assert.commandWorked(st.s.getDB(dbName).getCollection(collName).insert({_id: 0}));
        assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));

        setAllowChunkOperationsOnConfigsvr(st, ns, false);
        assert.commandFailedWithCode(
            st.s.adminCommand({moveRange: ns, min: {_id: MinKey}, toShard: st.shard1.shardName}),
            ErrorCodes.ConflictingOperationInProgress,
        );
        assert.commandFailedWithCode(
            st.s.adminCommand({moveRange: ns, max: {_id: MaxKey}, toShard: st.shard1.shardName}),
            ErrorCodes.ConflictingOperationInProgress,
        );
        setAllowChunkOperationsOnConfigsvr(st, ns, true);

        const infos = getMigrationTerminationInfos(st.shard0, ns, 2);
        for (const info of infos) {
            assert.eq("failed", info.status, tojson(info));
            assert.eq(ns, info.namespace, tojson(info));
            assert.docEq({_id: {$minKey: 1}}, info.min);
            assert.docEq({_id: {$maxKey: 1}}, info.max);
        }
    })();
}

st.stop();
