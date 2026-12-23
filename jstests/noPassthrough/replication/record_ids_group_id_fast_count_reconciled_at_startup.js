/*
 * Tests that startup reconciles the recordIdsGroupId fast count after shutdown-time
 * rollback-to-stable reverts a fenced clear.
 *
 * A fenced clear is timestamped at its fencing no-op's OpTime so that rollback-to-stable reverts
 * them together, but the legacy fast count lives in a buffered store that rollback-to-stable never
 * touches. A clean shutdown before the clear becomes stable therefore resurrects the marker
 * document with a stale count of zero, and startup oplog recovery replays the fencing no-op and
 * re-runs the clear on top of the stale count. Without the startup reconcile, the replayed clear
 * decrements the stale zero to -1 and validation reports a corrupt namespace. With it, the
 * reconcile sets the count to one for the resurrected document, the replayed clear brings it back
 * to zero, and the collection ends up empty and consistent.
 *
 * The test holds the commit point behind the clear so the clear can never become stable: with
 * nodes C and D not replicating, the term-2 no-op lives on A and B only, short of the three votes
 * a four-node set needs to commit it. A applies it and clears its marker, but A's stable timestamp
 * stays behind, so the shutdown-time rollback-to-stable reverts the clear.
 *
 * @tags: [
 *   requires_replication,
 *   # The test restarts the node and asserts on state persisted across the restart.
 *   requires_persistence,
 * ]
 */
import {describe, it, before, after} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {restartServerReplication, stopServerReplication} from "jstests/libs/write_concern_util.js";

const markerCollName = "replset.recordIdsGroupId";
// The "Cleared the Replicated RecordIds groupId on applying a new-primary no-op that does not
// announce this node's group" log.
const kClearLogId = 13811001;

describe("recordIdsGroupId fast count reconcile at startup", function () {
    const rst = new ReplSetTest({
        name: jsTestName(),
        nodes: 4,
        nodeOptions: {syncdelay: 1, setParameter: {featureFlagRecordIdsReplicated: true}},
        // Chaining must stay off so that every node syncs from the primary: the test stalls two
        // members' producers to hold the commit point behind, and a node chained to a stalled
        // member would starve just as thoroughly as the stalled member itself.
        settings: {chainingAllowed: false},
    });

    before(function () {
        rst.startSet();
        rst.initiate();
    });

    after(function () {
        rst.stopSet();
    });

    it("repairs the count left stale by a shutdown-reverted fenced clear", function () {
        const nodeA = rst.getPrimary();

        // A persistence provider that mandates replicated RecordIds never mints or stores the
        // marker: membership is a fixed sentinel and the collection does not exist, so there is
        // nothing to reconcile.
        const providerProps = assert.commandWorked(
            nodeA.adminCommand({persistenceProviderProperties: 1}),
        );
        if (providerProps.shouldUseReplicatedRecordIds) {
            jsTest.log.info(
                "The persistence provider mandates replicated RecordIds, so no marker is ever stored. Skipping.",
            );
            return;
        }

        const others = rst.nodes.filter((node) => node.host !== nodeA.host);
        const [nodeB, nodeC, nodeD] = others;
        const markerColl = nodeA.getDB("local").getCollection(markerCollName);

        // The term-1 step-up mints the groupId marker.
        assert.soon(() => markerColl.findOne() !== null, "step-up must mint a recordIdsGroupId");

        // Wait for the mint to become stable, so that only the clear that follows is reverted by
        // the shutdown-time rollback-to-stable.
        const minted = markerColl.findOne();
        assert.soon(() => {
            const status = nodeA.adminCommand({replSetGetStatus: 1});
            return (
                status.lastStableRecoveryTimestamp &&
                bsonWoCompare(status.lastStableRecoveryTimestamp, minted.foundingOpTime.ts) >= 0
            );
        }, "the mint must become stable");

        // Stall the commit point: with C and D not replicating, the term-2 no-op reaches only A
        // and B, and two of four voting members cannot form a majority.
        stopServerReplication(nodeC);
        stopServerReplication(nodeD);

        // Every node holds the group through initial sync adoption, so a plain secondary would
        // re-announce the held group at step-up and A would not clear. A flag-off restart drops
        // B's marker before it joins replication, making B groupless. Its term-2 no-op then
        // announces no group, which does not match the marker A holds.
        const nodeIdB = rst.getNodeId(nodeB);
        rst.restart(nodeIdB, {setParameter: {featureFlagRecordIdsReplicated: false}});
        rst.waitForMyState(rst.nodes[nodeIdB], ReplSetTest.State.SECONDARY);

        // The step-up must not wait for every node to be synced first: C and D are deliberately
        // stalled behind.
        rst.stepUp(rst.nodes[nodeIdB], {awaitReplicationBeforeStepUp: false});
        assert.soon(
            () => checkLog.getFilteredLogMessages(nodeA, kClearLogId, {}).length > 0,
            "node A must clear its marker on applying the new-primary no-op",
        );

        // Give the IndexBuildsCoordinator step-up thread, which can outlive its work by a couple
        // of seconds, time to exit so that the shutdown below does not wait on it.
        sleep(5000);

        // A clean shutdown runs rollback-to-stable at the last stable timestamp, which precedes
        // the uncommitted clear: the marker document is resurrected with a stale count of zero.
        const nodeIdA = rst.getNodeId(nodeA);
        rst.restart(nodeIdA);
        rst.awaitSecondaryNodes();

        const restartedA = rst.nodes[nodeIdA];
        const restartedColl = restartedA.getDB("local").getCollection(markerCollName);
        const docs = restartedColl.find().toArray();

        // Startup oplog recovery replays the fencing no-op and re-runs the clear on the
        // resurrected document, so the collection ends up empty.
        assert.eq(docs.length, 0, "recovery replay must re-clear the resurrected marker", {docs});

        // The startup reconcile is what makes the count land on zero rather than -1: it sets the
        // count to one for the resurrected document before recovery replay re-runs the clear.
        assert.eq(
            restartedColl.stats().count,
            docs.length,
            "the fast count must match the documents after startup",
        );

        const validateRes = assert.commandWorked(restartedColl.validate({full: true}));
        assert(validateRes.valid, "validate must pass", {validateRes});

        // Let C and D catch up so that stopSet's data consistency checks pass.
        restartServerReplication(nodeC);
        restartServerReplication(nodeD);
        rst.awaitReplication();
    });
});
