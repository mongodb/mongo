/**
 * A write between a successful dry run and the handoff must not cause a failed binding election.
 * A third, caught-up node satisfies the ordinary stepdown checks while the requester is behind.
 * @tags: [requires_replication, multiversion_incompatible]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {restartServerReplication, stopServerReplication} from "jstests/libs/write_concern_util.js";
import {checkLog} from "src/mongo/shell/check_log.js";

describe("Priority takeover during writes", function () {
    const rst = new ReplSetTest({nodes: 3});
    let primary;
    let candidate;

    before(function () {
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();
        candidate = rst.getSecondaries()[0];
    });

    after(function () {
        rst.stopSet();
    });

    it("waits for the requesting secondary before relinquishing the term", function () {
        const status = () => assert.commandWorked(primary.adminCommand({replSetGetStatus: 1}));
        const originalTerm = status().term;
        const config = assert.commandWorked(primary.adminCommand({replSetGetConfig: 1})).config;
        config.members.find((member) => member.host === candidate.host).priority = 2;
        config.version++;
        // Use an ordinary election timeout instead of ReplSetTest's long default.
        config.settings.electionTimeoutMillis = 15000;
        const pause = configureFailPoint(primary, "stepdownHangBeforeRSTLEnqueue");
        let stalled = false;
        try {
            assert.commandWorked(primary.adminCommand({replSetReconfig: config}));
            pause.wait();
            stopServerReplication(candidate);
            stalled = true;
            const db = primary.getDB("priority_handoff");
            assert.commandWorked(db.runCommand({
                insert: "markers",
                documents: [{_id: 1}],
                writeConcern: {w: 2},
            }));
            pause.off();
            checkLog.containsJson(primary, 962662, {});
            assert.eq(originalTerm, status().term);
            assert.eq(ReplSetTest.State.PRIMARY, status().myState);
        } finally {
            if (stalled) {
                restartServerReplication(candidate);
            }
            pause.off();
        }
        rst.waitForState(candidate, ReplSetTest.State.PRIMARY);
        const result = assert.commandWorked(candidate.adminCommand({replSetGetStatus: 1}));
        assert.eq(originalTerm + 1, result.term);
        assert.eq(1, candidate.getDB("priority_handoff").markers.countDocuments({_id: 1}));
    });
});
