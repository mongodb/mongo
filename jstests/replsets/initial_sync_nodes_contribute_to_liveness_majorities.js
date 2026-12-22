/*
 * Tests that nodes in initial sync are considered a part of the liveness majority. This test starts
 * with a two-node replica set. We then add a secondary and force it to hang in initial sync. We
 * proceed to remove all communication for the other secondary. We verify that the primary does not
 * step down and no elections were called, since the node in initial sync contributes to the
 * liveness majority.
 *
 * Then, we verify that nodes in initial sync do not vote in elections. This is done by stepping
 * down the primary, waiting for it to become a secondary, and allowing it to run for primary again.
 * Since the other secondary is disconnected, the election fails, because the initial sync node
 * refuses to vote.
 *
 * @tags: [
 *   requires_mongobridge,
 *   # The second half of this test asserts the STARTUP2 vote refusal, which does not exist on
 *   # earlier versions.
 *   multiversion_incompatible,
 * ]
 */
import {kDefaultWaitForFailPointTimeout} from "jstests/libs/fail_point_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {reconfig, waitForState} from "jstests/replsets/rslib.js";

const name = jsTestName();
const rst = new ReplSetTest({
    name,
    nodes: [{}, {rsConfig: {priority: 0}}],
    useBridge: true,
});
rst.startSet();
rst.initiate();

const primary = rst.getPrimary();
const secondary = rst.getSecondaries()[0];

const initialSyncSecondary = rst.add({
    rsConfig: {priority: 0, votes: 0},
    setParameter: {
        "failpoint.initialSyncHangBeforeFinish": tojson({mode: "alwaysOn"}),
    },
});

rst.reInitiate();

// Add the new node with votes:0 and then give it votes:1 to avoid 'newlyAdded' and mimic a resync,
// where a node is in initial sync with 1 vote.
let nextConfig = rst.getReplSetConfigFromNode(0);
nextConfig.members[2].votes = 1;
nextConfig.settings.electionTimeoutMillis = 3000;
nextConfig.settings.heartbeatIntervalMillis = 250;
reconfig(rst, nextConfig, false /* force */, true /* wait */);

assert.commandWorked(
    initialSyncSecondary.adminCommand({
        waitForFailPoint: "initialSyncHangBeforeFinish",
        timesEntered: 1,
        maxTimeMS: kDefaultWaitForFailPointTimeout,
    }),
);

secondary.disconnect(primary);

// Verify that the primary should not step down due to not seeing a quorum. This is because the
// primary should be receiving heartbeats from the initial sync node. We specifically look for the
// 'Can't see a majority of the set, relinquishing primary' log message.
assert.throws(() => checkLog.containsJson(primary, 21809, {} /* attrs */, 3000));

assert.eq(primary, rst.getPrimary());

// Verify that the term is still 1, so the primary did not call any elections.
let primaryReplSetStatus = assert.commandWorked(primary.adminCommand({replSetGetStatus: 1}));
assert.eq(1, primaryReplSetStatus.term);

// Step down the primary and prevent it from running for elections with a high freeze timeout.
assert.soonNoExcept(() => {
    primary.adminCommand({
        replSetStepDown: ReplSetTest.kForeverSecs,
        force: true,
    });
    return primary.adminCommand({replSetGetStatus: 1}).myState !== ReplSetTest.State.PRIMARY;
}, "primary did not step down");
waitForState(primary, ReplSetTest.State.SECONDARY);

// Unfreeze the primary so that it can run for election. It should immediately run for election as
// no other nodes are able to call for an election.
assert.commandWorked(primary.adminCommand({replSetFreeze: 0}));

// The only other voter the old primary can reach is the initial sync node, which does not vote, so
// the old primary's re-election fails for lack of a majority.
checkLog.contains(primary, 21440 /* "Not running for primary, we received insufficient votes" */);

// No node can have been elected: the initial sync node's refusal leaves the old primary short of a
// majority, and the disconnected secondary cannot reach a majority either.
for (const node of [primary, secondary, initialSyncSecondary]) {
    assert.neq(
        node.adminCommand({replSetGetStatus: 1}).myState,
        ReplSetTest.State.PRIMARY,
        "a node became primary despite the STARTUP2 vote refusal",
    );
}

// Since the primary sends a shut down command to all secondaries in `rst.stopSet()`, we reconnect
// the disconnected secondary to the primary to allow it to be shut down.
secondary.reconnect(primary);

assert.commandWorked(
    initialSyncSecondary.adminCommand({
        configureFailPoint: "initialSyncHangBeforeFinish",
        mode: "off",
    }),
);
waitForState(initialSyncSecondary, ReplSetTest.State.SECONDARY);

// The set recovers once the initial sync node can vote again: the old primary, the only
// priority-1 node, is elected.
assert.soon(() => rst.getPrimary() === primary, "old primary was not re-elected after recovery");

rst.stopSet();
