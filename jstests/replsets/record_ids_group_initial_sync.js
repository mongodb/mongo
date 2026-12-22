/**
 * Tests that logical initial sync joins the sync source's Replicated RecordIds group, cloning
 * in-scope collections with the sync source's recordIds, and that it completes groupless, logging
 * why, when the sync source is groupless or a membership change happens during the sync.
 *
 * @tags: [
 *   featureFlagRecordIdsReplicated,
 *   requires_initial_sync,
 *   requires_persistence,
 *   uses_prepare_transaction,
 *   uses_transactions,
 * ]
 */
import {PrepareHelpers} from "jstests/core/txns/libs/prepare_helpers.js";
import {
    hasRecordIdsReplicated,
    restartGroupless,
    validateShowRecordIdReplicatesAcrossNodes,
} from "jstests/libs/collection_write_path/replicated_record_ids_utils.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const dbName = "test";
// Created without recordIdsReplicated, so only a node that joins the group clones its recordIds.
const collName = "optionless";

const kJoinedLogId = 13823106;
const kGrouplessLogId = 13823104;
const kFoundedAfterBeginFetchingLogId = 13823103;
const kClearedOnNewPrimaryNoopLogId = 13811001;

function getGroupIdDoc(conn) {
    return conn.getDB("local").getCollection("replset.recordIdsGroupId").findOne();
}

function getLastNewPrimaryNoop(conn) {
    const noops = conn
        .getDB("local")
        .oplog.rs.find({op: "n", "o.msg": "new primary"})
        .sort({$natural: -1})
        .limit(1)
        .toArray();
    assert.eq(noops.length, 1, "no new-primary no-op", {host: conn.host});
    return noops[0];
}

/**
 * Adds a non-voting node that initial syncs from 'syncSource' in a single attempt, and enables
 * 'failPointName' on it first if given. Returns the node and the failpoint.
 */
function addJoiner(rst, syncSource, {failPointName, failPointData} = {}) {
    const joiner = rst.add({
        rsConfig: {priority: 0, votes: 0},
        setParameter: {
            "failpoint.forceSyncSourceCandidate": tojson({
                mode: "alwaysOn",
                data: {hostAndPort: syncSource.host},
            }),
            numInitialSyncAttempts: 1,
            // Clone one document per batch, so that kWhileCloning pauses partway through the
            // collection.
            collectionClonerBatchSize: 1,
        },
    });
    const failPoint = failPointName
        ? configureFailPoint(joiner, failPointName, failPointData)
        : null;
    rst.reInitiate();
    return {joiner, failPoint};
}

const kWhileCloning = {
    failPointName: "initialSyncHangDuringCollectionClone",
    failPointData: {namespace: `${dbName}.${collName}`, numDocsToClone: 2},
};
const kAfterCloning = {failPointName: "initialSyncHangAfterDataCloning"};
// The joiner has read the sync source's group, but its cloner has not yet connected to the sync
// source.
const kBeforeCloning = {failPointName: "initialSyncHangBeforeSplittingControlFlow"};
// The query then runs against the sync source as it is when the pause ends.
const kBeforeQuery = {
    failPointName: "hangBeforeClonerStage",
    failPointData: {cloner: "CollectionCloner", stage: "query", nss: `${dbName}.${collName}`},
};
// While paused here, the joiner holds its initial syncer's mutex, so commands that need it, such
// as replSetGetStatus, block. Don't send them to the joiner, directly or through ReplSetTest.
const kAfterBeginApplyingTimestamp = {
    failPointName: "initialSyncHangAfterGettingBeginApplyingTimestamp",
};

function assertCompletedGroupless(joiner, reason) {
    assert.eq(getGroupIdDoc(joiner), null, "joiner holds a groupId", {host: joiner.host});
    checkLog.containsJson(joiner, kGrouplessLogId, {reason});
}

/**
 * Elects 'node' while a joiner is initial syncing from 'syncSource', without waiting for the joiner
 * to replicate. Waits for 'syncSource' to replicate the new primary's no-op, so that the joiner's
 * sync applies it.
 */
function stepUpDuringJoin(rst, node, syncSource) {
    rst.awaitReplication(null, null, [node]);
    rst.stepUp(node, {awaitReplicationBeforeStepUp: false});
    rst.awaitReplication(null, null, [syncSource]);
}

describe("Logical initial sync joining the Replicated RecordIds group", function () {
    beforeEach(function () {
        this.rst = new ReplSetTest({nodes: 2});
        this.rst.startSet();
        this.rst.initiate();
        this.primary = this.rst.getPrimary();
        this.secondary = this.rst.getSecondary();
        this.group = getGroupIdDoc(this.primary);
        assert(this.group, "the primary did not mint a group at its first election");

        // The surviving documents have recordIds 1, 3, 5, 7 and 9, which a node that clones by _id
        // alone would renumber. The last document is the largest a user can store, so it is over
        // that size when cloned together with its recordId.
        const fp = configureFailPoint(this.primary, "overrideRecordIdsReplicatedFalse");
        assert.commandWorked(this.primary.getDB(dbName).createCollection(collName));
        fp.off();
        const coll = this.primary.getDB(dbName)[collName];
        assert.commandWorked(coll.insert([...Array(10).keys()].map((i) => ({_id: i}))));
        assert.commandWorked(coll.remove({_id: {$mod: [2, 1]}}));
        const {maxBsonObjectSize} = assert.commandWorked(this.primary.adminCommand({hello: 1}));
        const pad = "x".repeat(maxBsonObjectSize - Object.bsonsize({_id: 10, pad: ""}));
        assert.commandWorked(coll.insert({_id: 10, pad}));
        this.rst.awaitReplication();
    });

    afterEach(function () {
        this.rst.stopSet();
    });

    it("joins the sync source's group with its recordIds", function () {
        // The secondary joined too, in its initial sync during initiate.
        assert.docEq(this.group, getGroupIdDoc(this.secondary));

        let {joiner} = addJoiner(this.rst, this.primary);
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assert.docEq(this.group, getGroupIdDoc(joiner));
        checkLog.containsJson(joiner, kJoinedLogId);
        joiner.setSecondaryOk();
        assert(!hasRecordIdsReplicated(joiner.getDB(dbName), collName));
        validateShowRecordIdReplicatesAcrossNodes([this.primary, joiner], dbName, collName);

        joiner = this.rst.restart(joiner);
        this.rst.awaitSecondaryNodes(null, [joiner]);
        assert.docEq(this.group, getGroupIdDoc(joiner));

        // Elected, the joiner re-announces the group instead of minting one.
        const config = this.rst.getReplSetConfigFromNode();
        const member = config.members.find((m) => m.host === joiner.host);
        member.votes = 1;
        member.priority = 1;
        config.version++;
        assert.commandWorked(this.primary.adminCommand({replSetReconfig: config}));
        this.rst.awaitNodesAgreeOnConfigVersion();
        this.rst.stepUp(joiner);
        assert.docEq(
            {groupId: this.group.groupId, foundingOpTime: this.group.foundingOpTime},
            getLastNewPrimaryNoop(joiner).o.recordIdsGroup,
        );
    });

    it("completes groupless from a groupless sync source", function () {
        this.secondary = restartGroupless(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [this.secondary]);

        const {joiner} = addJoiner(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assertCompletedGroupless(joiner, "sourceGroupless");
    });

    it("joins when a new primary re-announces the group during the sync", function () {
        const {joiner, failPoint} = addJoiner(this.rst, this.primary, kWhileCloning);
        failPoint.wait();
        // The secondary holds the group too, so it re-announces the group when elected.
        stepUpDuringJoin(this.rst, this.secondary, this.primary);
        failPoint.off();
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assert.docEq(this.group, getGroupIdDoc(joiner));
        checkLog.containsJson(joiner, kJoinedLogId);
    });

    for (const [phase, pause] of [
        ["while cloning", kWhileCloning],
        ["after cloning", kAfterCloning],
    ]) {
        it(`completes groupless when a groupless node is elected ${phase}`, function () {
            this.secondary = restartGroupless(this.rst, this.secondary);
            this.rst.awaitSecondaryNodes(null, [this.secondary]);

            const {joiner, failPoint} = addJoiner(this.rst, this.primary, pause);
            failPoint.wait();
            stepUpDuringJoin(this.rst, this.secondary, this.primary);
            const newGroup = getGroupIdDoc(this.secondary);
            assert(newGroup, "the groupless node did not mint a group when elected");
            assert.neq(tojson(this.group.groupId), tojson(newGroup.groupId));
            failPoint.off();
            this.rst.awaitSecondaryNodes(null, [joiner]);

            // The sync source left its group on applying the new primary's no-op, so the joiner's
            // recheck after cloning finds the group gone.
            checkLog.containsJson(this.primary, kClearedOnNewPrimaryNoopLogId);
            assertCompletedGroupless(joiner, "sourceMembershipChanged");

            // The recordIds the joiner assigns itself from now on don't collide with the cloned
            // ones.
            const coll = this.secondary.getDB(dbName)[collName];
            assert.commandWorked(coll.insert([{_id: 100}, {_id: 101}]));
            this.rst.awaitReplication();
            this.rst.checkReplicatedDataHashes();
        });
    }

    it("reads the sync source's group after the beginApplyingTimestamp", function () {
        const {joiner, failPoint} = addJoiner(
            this.rst,
            this.secondary,
            kAfterBeginApplyingTimestamp,
        );
        failPoint.wait();
        // Removing the sync source's group now makes the joiner groupless only if it reads the
        // group after this point.
        assert.commandWorked(
            this.secondary.getDB("local").runCommand({drop: "replset.recordIdsGroupId"}),
        );
        failPoint.off();
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assertCompletedGroupless(joiner, "sourceGroupless");
    });

    it("completes groupless when its sync source founds its group during the sync", function () {
        this.secondary = restartGroupless(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [this.secondary]);

        const {joiner, failPoint} = addJoiner(
            this.rst,
            this.secondary,
            kAfterBeginApplyingTimestamp,
        );
        failPoint.wait();
        // Elected, the groupless sync source founds a group after the joiner's
        // beginFetchingTimestamp. ReplSetTest.stepUp would send replSetGetStatus to the joiner.
        this.rst.awaitReplication(null, null, [this.secondary]);
        assert.soonNoExcept(() => {
            assert.commandWorked(this.secondary.adminCommand({replSetStepUp: 1}));
            return true;
        });
        assert.soon(
            () => assert.commandWorked(this.secondary.adminCommand({hello: 1})).isWritablePrimary,
        );
        assert(getGroupIdDoc(this.secondary), "the groupless node did not mint a group");
        failPoint.off();
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assertCompletedGroupless(joiner, "foundedAfterBeginFetchingTxnTimestamp");
    });

    it("completes groupless when a transaction prepared before the founding commits after the sync", function () {
        this.secondary = restartGroupless(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [this.secondary]);

        // Elected after the prepare, the groupless secondary founds a group after the joiner's
        // beginFetchingTimestamp, which is the prepare's, but before its beginApplyingTimestamp.
        const session = this.primary.startSession();
        session.startTransaction();
        assert.commandWorked(session.getDatabase(dbName)[collName].insert({_id: 100}));
        const prepareTimestamp = PrepareHelpers.prepareTransaction(session);
        // TODO SERVER-140071: The secondary will not found a group while the transaction is
        // prepared.
        this.rst.stepUp(this.secondary);
        assert(getGroupIdDoc(this.secondary), "the groupless node did not mint a group");

        const {joiner} = addJoiner(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [joiner]);

        assertCompletedGroupless(joiner, "foundedAfterBeginFetchingTxnTimestamp");
        checkLog.containsJson(joiner, kFoundedAfterBeginFetchingLogId, {
            beginFetchingTimestamp: ({$timestamp: {t, i}}) =>
                timestampCmp(Timestamp(t, i), prepareTimestamp) === 0,
        });

        // The joiner commits the transaction it reconstructed at the end of its sync.
        assert.commandWorked(
            this.secondary.adminCommand({
                commitTransaction: 1,
                commitTimestamp: prepareTimestamp,
                lsid: session.getSessionId(),
                txnNumber: NumberLong(session.getTxnNumber_forTesting()),
                autocommit: false,
            }),
        );
        this.rst.awaitReplication();
        this.rst.checkReplicatedDataHashes();
    });

    for (const [phase, pause] of [
        ["before cloning", kBeforeCloning],
        ["while cloning", kBeforeQuery],
    ]) {
        it(`completes groupless when its sync source restarts without its group ${phase}`, function () {
            const {joiner, failPoint} = addJoiner(this.rst, this.secondary, pause);
            failPoint.wait();
            // Move the sync source's stable timestamp past the joiner's beginApplyingTimestamp, so
            // that its clean shutdown doesn't fail the attempt.
            assert.commandWorked(
                this.primary.getDB(dbName).other.insert({_id: 0}, {writeConcern: {w: "majority"}}),
            );
            this.rst.awaitLastOpCommitted(null, [this.secondary]);
            this.secondary = restartGroupless(this.rst, this.secondary);
            this.rst.awaitSecondaryNodes(null, [this.secondary]);
            failPoint.off();
            this.rst.awaitSecondaryNodes(null, [joiner]);

            // The joiner rechecks the sync source's group after cloning.
            assertCompletedGroupless(joiner, "sourceMembershipChanged");
        });
    }
});
