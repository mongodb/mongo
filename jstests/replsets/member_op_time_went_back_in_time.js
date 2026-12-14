/**
 * Tests that a member going back in time is logged and counted by the members that exchange heartbeats with it.
 *
 * A member reports its own lastWritten optime in every heartbeat. That report goes
 * backwards if the member comes back with older data than it had before, for example because it was
 * restored from a backup or synced from a node holding a stale copy of the data. Test that the members
 * that receive heartbeats from it log and count the event.
 *
 * @tags: [requires_fcv_91, requires_persistence]
 */

import {checkLog} from "src/mongo/shell/check_log.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

// The log emitted whenever a member reports a lastWritten opTime lower than the one it reported in
// its previous heartbeat response.
const kOpTimeWentBackInTimeLogId = 13529500;

const dbName = jsTestName();

const rst = new ReplSetTest({
    name: dbName,
    nodes: 3,
    settings: {heartbeatIntervalMillis: 500, electionTimeoutMillis: 10000},
});
rst.startSet();
rst.initiate();

const primary = rst.getPrimary();
const secondaryToRestartId = rst.getNodeId(rst.getSecondaries()[0]);
const secondaryToRestartHost = rst.nodes[secondaryToRestartId].host;
const otherSecondary = rst
    .getSecondaries()
    .find((node) => rst.getNodeId(node) !== secondaryToRestartId);

/**
 * Returns whether 'node' has heard the restarted secondary report an optime at least as high as its
 * own, from its replSetGetStatus view of the set.
 */
function heardAdvancedOptime(node) {
    const status = assert.commandWorked(node.adminCommand({replSetGetStatus: 1}));
    const self = status.members.find((m) => m.self);
    const restarted = status.members.find((m) => m.name === secondaryToRestartHost);
    assert(restarted, "restarted secondary is missing from replSetGetStatus", {status});
    return bsonWoCompare(restarted.optime, self.optime) >= 0;
}

// Let the selected secondary catch up, and keep a copy of its data at this point in time.
rst.awaitReplication();
const staleDbPath = MongoRunner.dataPath + dbName + "_stale";
rst.stop(secondaryToRestartId);
copyDir(rst.getDbPath(secondaryToRestartId), staleDbPath);

// Bring the restarted secondary back and let it advance past the copy, so that restarting from the copy puts it
// back in time. Sleep first so that the new writes are stamped at least a couple of seconds after the copy's
// oplog tip: the lag and the behind-max gauge are measured in whole seconds, so a sub-second regression would
// honestly report zero and the assertions below could not tell it apart from no regression at all.
sleep(2000);
rst.restart(secondaryToRestartId);
const coll = primary.getDB(dbName).getCollection("coll");
assert.commandWorked(
    coll.insertMany([...Array(1000).keys()].map((n) => ({_id: n, padding: "x".repeat(1000)}))),
);
rst.awaitReplication();

// The event is detected relative to the optime the restarted node reported in its previous heartbeat
// response, so wait until both nodes that exchange heartbeats with it (the primary and the other
// secondary) have heard it report an optime at least as high as their own. That is above the optime
// in the copy we are about to restore, which makes the restarted node going back in time a change
// both nodes can see.
assert.soon(
    function () {
        return [primary, otherSecondary].every(heardAdvancedOptime);
    },
    "the nodes never heard the restarted node report its advanced optime",
    60 * 1000,
);

// The counters are process-global, so they may already have counted dips other than the restart's,
// e.g. node rolling back an entry it wrote during a brief primary bid before stepping down. Snapshot
// them beforehand: the restart's regression must count as a new event on each node.
const countersBefore = new Map(
    [primary, otherSecondary].map((node) => [
        node.host,
        node.getDB(dbName).serverStatus().metrics.repl.memberOpTimeWentBackInTime,
    ]),
);

// Restart the selected secondary from the stale copy of its data. rsSyncApplyStop blocks it from
// applying oplog entries, so it keeps reporting the stale optime instead of catching up.
rst.restart(secondaryToRestartId, {
    dbpath: staleDbPath,
    setParameter: {"failpoint.rsSyncApplyStop": tojson({mode: "alwaysOn"})},
});

/**
 * Asserts that 'node', which exchanges heartbeats with the restarted secondary, has detected in its
 * metrics and logs that the restarted secondary's lastWritten opTime went back in time, and that
 * the restarted secondary has not caught back up yet.
 */
function expectDetectedRestartedSecondaryGoingBackInTime(node) {
    const wentBackInTimeBefore = countersBefore.get(node.host);
    assert.soon(
        function () {
            // The restart's regression must count as a new event. It cannot be required to be the
            // only one: a member can roll back at any time, e.g. losing a brief primary bid during
            // initiate, and that also counts.
            return (
                node.getDB(dbName).serverStatus().metrics.repl.memberOpTimeWentBackInTime >
                wentBackInTimeBefore
            );
        },
        "the node never counted the restarted secondary's lastWritten going back in time",
        60 * 1000,
    );
    checkLog.containsJson(node, kOpTimeWentBackInTimeLogId, {member: secondaryToRestartHost});
    checkLog.containsJson(node, kOpTimeWentBackInTimeLogId, {
        memberId: `MemberId(${secondaryToRestartId})`,
    });
    checkLog.containsJson(node, kOpTimeWentBackInTimeLogId, {approxLagSeconds: (v) => v > 0});

    // The restarted secondary is behind the highest optime it ever reported, so the node reports
    // how many seconds behind it is. This is also the not-caught-up-yet check: the catch-up
    // counter is process-global and other members' spontaneous lastWritten flaps count towards it
    // too, so it cannot be asserted to be unchanged here.
    const behindMax = assert.commandWorked(node.adminCommand({serverStatus: 1})).metrics.repl
        .approxSecondsMemberOpTimeBehindMax;
    assert.gt(
        behindMax,
        0,
        "the node never reported the restarted secondary's seconds behind its highest reported optime",
        {behindMax},
    );
}

// The primary and the other secondary both exchange heartbeats with the restarted secondary, so
// they each detect and report the event independently.
for (const node of [primary, otherSecondary]) {
    expectDetectedRestartedSecondaryGoingBackInTime(node);
}

// Disable rsSyncApplyStop to allow clean shutdown of applier.
assert.commandWorked(
    rst.nodes[secondaryToRestartId].adminCommand({
        configureFailPoint: "rsSyncApplyStop",
        mode: "off",
    }),
);

// Once the restarted secondary applies the ops it missed it reports an optime at least as high as
// the highest one it ever reported again, catching up. Both of the nodes that detected the event
// count the catch-up.
for (const node of [primary, otherSecondary]) {
    assert.soon(
        function () {
            return node.getDB(dbName).serverStatus().metrics.repl.memberOpTimeCaughtUpToMax > 0;
        },
        "the node never counted the restarted secondary catching up to its highest reported optime",
        60 * 1000,
    );
}
rst.stopSet();
