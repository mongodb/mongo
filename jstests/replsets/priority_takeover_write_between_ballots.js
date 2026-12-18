/**
 * Regression test for https://jira.mongodb.org/browse/SERVER-141888.
 *
 * A successful dry run must not cost a healthy primary its term if a write makes the
 * priority candidate stale before the binding vote. Both failpoints exist on upstream master.
 *
 * @tags: [requires_replication, multiversion_incompatible]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {checkLog} from "src/mongo/shell/check_log.js";

describe("Write between priority takeover ballots", function () {
    const rst = new ReplSetTest({
        nodes: 3,
        nodeOptions: {setParameter: {writePeriodicNoops: false}},
    });

    before(function () {
        rst.startSet();
        rst.initiate();
    });

    after(function () {
        rst.stopSet();
    });

    it("keeps the incumbent in its term until the requester can win", function () {
        const primary = rst.getPrimary();
        const [candidate, otherVoter] = rst.getSecondaries();
        const db = primary.getDB("priority_takeover_race");
        assert.commandWorked(db.runCommand({create: "markers", writeConcern: {w: 3}}));
        const status = (node) => assert.commandWorked(node.adminCommand({replSetGetStatus: 1}));
        const originalTerm = status(primary).term;
        const electionTerm = Number(originalTerm) + 1;
        const config = assert.commandWorked(primary.adminCommand({replSetGetConfig: 1})).config;
        config.members.find((member) => member.host === candidate.host).priority = 2;
        config.settings.electionTimeoutMillis = 30000;
        config.version++;

        const marker = {_id: "between-ballots"};
        const parkedReplies = [];
        const holdMarker = configureFailPoint(candidate, "stopReplProducerOnDocument", {
            document: marker,
        });
        try {
            // Neither vote reply may reach the requester until after the write. With three
            // voters, receiving even one remote yes would already complete the dry run.
            for (const voter of [primary, otherVoter]) {
                parkedReplies.push(
                    configureFailPoint(voter, "waitAfterCommandFinishesExecution", {
                        commands: ["replSetRequestVotes"],
                    }),
                );
            }
            assert.commandWorked(primary.adminCommand({replSetReconfig: config}));
            for (const reply of parkedReplies) {
                reply.wait();
            }

            // Only the incumbent and otherVoter can acknowledge this write. Their dry-run
            // decisions have already been made, and the marker cannot enter the candidate's oplog.
            assert.commandWorked(db.runCommand({
                insert: "markers",
                documents: [marker],
                writeConcern: {w: 2, wtimeout: 10000},
            }));
            while (parkedReplies.length) {
                parkedReplies.pop().off();
            }

            // The upstream path finishes the binding ballot. The coordinated path releases
            // the transition lock while it waits for the requester to catch up.
            const staleVote = {
                term: electionTerm,
                dryRun: false,
                vote: "no",
                reason: /candidate's data is staler than mine/,
            };
            const hasStaleVote = () => checkLog.checkContainsOnceJson(candidate, 51799, staleVote);
            assert.soon(() => hasStaleVote() || checkLog.checkContainsOnceJson(primary, 962662, {}));
            if (hasStaleVote()) {
                checkLog.containsJson(candidate, 21444, {newTerm: electionTerm});
                checkLog.containsJson(candidate, 21448, {});
                const votes = checkLog.getFilteredLogMessages(candidate, 51799, staleVote);
                assert.eq(2, new Set(votes.map((entry) => entry.attr.from)).size);
                checkLog.containsJson(primary, 21402, {term: electionTerm});
                checkLog.containsJson(primary, 21358, {oldState: "PRIMARY", newState: "SECONDARY"});
                assert(false, "Priority takeover deposed the primary and lost both remote votes on freshness");
            }
            assert.eq(originalTerm, status(primary).term);
            assert.eq(ReplSetTest.State.PRIMARY, status(primary).myState);
        } finally {
            for (const reply of parkedReplies) {
                reply.off();
            }
            holdMarker.off();
        }
        rst.waitForState(candidate, ReplSetTest.State.PRIMARY);
        assert.eq(electionTerm, status(candidate).term);
        assert.eq(1, candidate.getDB(db.getName()).markers.countDocuments(marker));
    });
});
