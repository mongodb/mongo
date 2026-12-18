/**
 * Tests the Replicated RecordIds groupId clear on applying a new-primary no-op, during primary
 * catch-up. A primary-elect can catch up through a new-primary no-op from an earlier term that it
 * missed, and applies it like any secondary would.
 *
 * Both cases use nodes A, B and C:
 *   1. A, the term-1 primary, founds a group, and B is a member.
 *   2. C is elected in term 2 while A and B are not replicating, so its no-op exists only on C.
 *   3. B is elected in term 3 with A's vote, and catches up through C's no-op before it can accept
 *      writes.
 *
 * - If C is groupless, its no-op founds a new group. B leaves its group during catch-up and founds
 *   another once writable. A restart with the feature flag off makes C groupless.
 * - If C is a member, its no-op re-announces the group. B keeps the group and re-announces it.
 *
 * Initial sync does not yet join a group, so the test seeds membership directly. A seed only works
 * on a node that has never held a group, so each case runs on its own replica set.
 * TODO SERVER-138231: once logical initial sync joins the group, remove seedGroup and its calls.
 *
 * @tags: [
 *   featureFlagRecordIdsReplicated,
 *   requires_persistence,
 *   requires_replication,
 * ]
 */
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {restartServerReplication, stopServerReplication} from "jstests/libs/write_concern_util.js";
import {getLatestOp} from "jstests/replsets/rslib.js";

const kGroupIdCollName = "replset.recordIdsGroupId";
const kMintLogId = 13810601;
const kReannounceLogId = 13810602;
const kClearLogId = 13811001;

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

function announcedGroup(noop) {
    const group = noop.o.recordIdsGroup;
    assert(group, "no recordIdsGroup announced", {noop});
    return {groupId: group.groupId, foundingOpTime: group.foundingOpTime};
}

function opTimeOf(entry) {
    return {ts: entry.ts, t: entry.t};
}

function getGroupIdDoc(conn) {
    return conn.getDB("local").getCollection(kGroupIdCollName).findOne();
}

function assertHoldsGroup(conn, group) {
    const doc = getGroupIdDoc(conn);
    assert(doc, "node holds no groupId", {host: conn.host});
    assert.docEq({_id: "recordIdsGroupId", ...group}, doc);
}

function getLogs(conn, id) {
    return checkLog.getFilteredLogMessages(conn, id, {});
}

/**
 * Makes the secondary 'conn', which has never held a group, a member of 'group', standing in for
 * an initial sync that joined it, and returns the restarted connection. The restart loads the
 * membership from disk.
 * TODO SERVER-141275: remove once logical initial sync joins the group.
 */
function seedGroup(rst, conn, group) {
    assert.eq(getGroupIdDoc(conn), null, "node already holds a groupId", {host: conn.host});
    assert.commandWorked(
        conn
            .getDB("local")
            .getCollection(kGroupIdCollName)
            .insert({_id: "recordIdsGroupId", ...group}),
    );
    conn = rst.restart(conn);
    rst.awaitSecondaryNodes(null, [conn]);
    assertHoldsGroup(conn, group);
    return conn;
}

/**
 * Makes the secondary 'conn' groupless, whether or not it holds a group, and returns the restarted
 * connection. Starting with the feature flag off drops the groupId collection, and starting with
 * the flag on again recreates it empty.
 */
function makeGroupless(rst, conn) {
    conn = rst.restart(conn, {setParameter: {featureFlagRecordIdsReplicated: false}});
    rst.awaitSecondaryNodes(null, [conn]);
    conn = rst.restart(conn, {setParameter: {featureFlagRecordIdsReplicated: true}});
    rst.awaitSecondaryNodes(null, [conn]);
    assert.eq(getGroupIdDoc(conn), null, "node still holds a groupId", {host: conn.host});
    return conn;
}

/**
 * Elects 'missedPrimary' in a new term while 'voter' and 'winner' do not replicate, so that its
 * new-primary no-op and writes exist only on it, then elects 'winner' in the next term with
 * 'voter''s vote. 'winner' is behind 'missedPrimary', so it catches up through the missed term
 * before it becomes writable. 'voter' must be the current primary. Returns 'missedPrimary''s
 * new-primary no-op and the opTime of the last write that only 'missedPrimary' had.
 */
function electAfterCatchingUpThroughMissedTerm(rst, {voter, missedPrimary, winner}) {
    assert.eq(rst.getPrimary(), voter);
    rst.awaitReplication();

    // Step the primary down, so that nothing writes while the nodes stop replicating at the same
    // point, and then wait for any writes that did not replicate yet.
    assert.commandWorked(
        voter.adminCommand({replSetStepDown: ReplSetTest.kForeverSecs, force: true}),
    );
    rst.awaitSecondaryNodes(null, [voter]);
    assert.soon(() => {
        const opTimes = rst.nodes.map((node) => tojson(opTimeOf(getLatestOp(node))));
        return opTimes.every((opTime) => opTime === opTimes[0]);
    }, "nodes did not reach the same last opTime");
    stopServerReplication([voter, winner]);

    // Neither of the other nodes is ahead of 'missedPrimary', so either can vote for it. Only
    // 'missedPrimary' has its new-primary no-op and the writes after it.
    rst.stepUp(missedPrimary, {awaitReplicationBeforeStepUp: false});
    const missedNoop = getLastNewPrimaryNoop(missedPrimary);
    assert.commandWorked(missedPrimary.getDB("test").coll.insert({_id: 1}, {writeConcern: {w: 1}}));
    const missedLastOpTime = opTimeOf(getLatestOp(missedPrimary));

    // 'winner' has none of the missed term's entries, so it can only apply them after its election
    // during primary catchup.
    const winnerLastOpTime = opTimeOf(getLatestOp(winner));
    assert.lt(timestampCmp(winnerLastOpTime.ts, missedNoop.ts), 0, "winner has the missed no-op", {
        winnerLastOpTime,
        missedNoop,
    });

    // 'missedPrimary' votes no because 'winner' is behind it, but 'voter' is at the same point as
    // 'winner', so it votes yes and 'winner' wins. 'winner' cannot become writable until it
    // catches up to 'missedPrimary', and catch-up never times out by default.
    rst.stepUp(winner, {awaitReplicationBeforeStepUp: false, awaitWritablePrimary: false});
    assert(
        !assert.commandWorked(winner.adminCommand({hello: 1})).isWritablePrimary,
        "the primary-elect became writable before catching up",
    );
    restartServerReplication(winner);
    assert.eq(rst.getPrimary(), winner);

    restartServerReplication(voter);
    rst.awaitReplication();
    return {missedNoop, missedLastOpTime};
}

/**
 * Asserts that 'winner' caught up to 'missedLastOpTime' after its election. Together with the check
 * that 'winner' did not have the missed term's entries before its election, this shows that it
 * applied them during catch-up.
 */
function assertCaughtUpTo(winner, missedLastOpTime) {
    const electionMetrics = assert.commandWorked(
        winner.adminCommand({serverStatus: 1}),
    ).electionMetrics;
    assert.eq(electionMetrics.numCatchUpsSucceeded, 1, "expected one successful catch-up", {
        electionMetrics,
    });
    const candidateMetrics = assert.commandWorked(
        winner.adminCommand({replSetGetStatus: 1}),
    ).electionCandidateMetrics;
    // Background writes on 'missedPrimary' can move the target past the test's last write.
    const target = candidateMetrics.targetCatchupOpTime;
    assert(
        Number(target.t) === Number(missedLastOpTime.t) &&
            timestampCmp(target.ts, missedLastOpTime.ts) >= 0,
        "catch-up target is before the missed term's last write",
        {candidateMetrics, missedLastOpTime},
    );
    assert.gt(candidateMetrics.numCatchUpOps, 0, "no ops applied in catch-up", {candidateMetrics});
}

describe("Replicated RecordIds groupId across primary catch-up", function () {
    beforeEach(function () {
        // Election timeouts are disabled by the fixture, so no node is elected unless the test
        // steps it up.
        this.rst = new ReplSetTest({nodes: 3});
        this.rst.startSet();
        this.rst.initiate();
        this.rst.awaitReplication();
        [this.a, this.b, this.c] = this.rst.nodes;
        assert.eq(this.rst.getPrimary(), this.a);

        // The first primary founded a group. The secondaries are groupless: initial sync does not yet
        // join the group, and applying the founding no-op never does. Seed B into the group.
        // TODO SERVER-138231: remove the seed once logical initial sync joins the group.
        this.groupA = announcedGroup(getLastNewPrimaryNoop(this.a));
        assertHoldsGroup(this.a, this.groupA);
        this.b = seedGroup(this.rst, this.b, this.groupA);
    });

    afterEach(function () {
        this.rst.stopSet();
    });

    it("leaves the group during catch-up and mints a new one once writable", function () {
        // C is groupless, so it founds a new group when elected in the missed term.
        this.c = makeGroupless(this.rst, this.c);
        const {missedNoop, missedLastOpTime} = electAfterCatchingUpThroughMissedTerm(this.rst, {
            voter: this.a,
            missedPrimary: this.c,
            winner: this.b,
        });
        const groupC = announcedGroup(missedNoop);
        assert.neq(tojson(this.groupA), tojson(groupC));
        assertCaughtUpTo(this.b, missedLastOpTime);

        // B left A's group on applying C's no-op during catch-up.
        const clearLogs = getLogs(this.b, kClearLogId);
        assert.eq(clearLogs.length, 1, "expected exactly one clear", {clearLogs});
        // Log attributes are relaxed extended JSON, so convert the logged OpTime back to BSON.
        const loggedOpTime = clearLogs[0].attr.newPrimaryNoopOpTime;
        assert.docEq(opTimeOf(missedNoop), {
            ts: Timestamp(loggedOpTime.ts.$timestamp.t, loggedOpTime.ts.$timestamp.i),
            t: NumberLong(loggedOpTime.t),
        });

        // B was groupless when it became writable, so it founded a new group at its own no-op.
        const winnerNoop = getLastNewPrimaryNoop(this.b);
        assert.gt(winnerNoop.t, missedNoop.t);
        const groupB = announcedGroup(winnerNoop);
        assert.docEq(opTimeOf(winnerNoop), groupB.foundingOpTime);
        assert.neq(tojson(this.groupA), tojson(groupB));
        assert.neq(tojson(groupC), tojson(groupB));
        assertHoldsGroup(this.b, groupB);
        assert.eq(getLogs(this.b, kMintLogId).length, 1);
        assert.commandWorked(this.b.getDB("test").coll.insert({_id: 2}));
    });

    it("keeps the group during catch-up and re-announces it once writable", function () {
        // C is a member of A's group, so it re-announces that group when elected in the missed
        // term.
        // TODO SERVER-138231: remove the seed once logical initial sync joins the group.
        this.c = seedGroup(this.rst, this.c, this.groupA);
        const {missedNoop, missedLastOpTime} = electAfterCatchingUpThroughMissedTerm(this.rst, {
            voter: this.a,
            missedPrimary: this.c,
            winner: this.b,
        });
        assert.docEq(this.groupA, announcedGroup(missedNoop));
        assertCaughtUpTo(this.b, missedLastOpTime);

        // B applied C's no-op during catch-up without leaving the group, and re-announced it.
        assert.eq(getLogs(this.b, kClearLogId).length, 0);
        const winnerNoop = getLastNewPrimaryNoop(this.b);
        assert.gt(winnerNoop.t, missedNoop.t);
        assert.docEq(this.groupA, announcedGroup(winnerNoop));
        assert.eq(getLogs(this.b, kMintLogId).length, 0);
        assert.eq(getLogs(this.b, kReannounceLogId).length, 1);
        for (const node of this.rst.nodes) {
            assertHoldsGroup(node, this.groupA);
        }
        assert.commandWorked(this.b.getDB("test").coll.insert({_id: 2}));
    });
});
