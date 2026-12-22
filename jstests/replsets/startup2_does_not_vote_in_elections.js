/**
 * Verifies that a node in STARTUP2 (initial sync) does not grant votes in elections.
 *
 * 1. Initiate a 3-node replica set and restart one secondary with a clean dbpath so that it
 *    re-runs initial sync. Unlike a newly added member, it keeps its vote in the config.
 * 2. Partition the other secondary from the primary so that the STARTUP2 node is the only other
 *    voter it can reach, and call replSetStepUp on it. With the refusal, the dry-run election has
 *    only the candidate's own vote, short of a majority, and the node does not become primary.
 * 3. Heal the partition and let the STARTUP2 node finish initial sync. The same replSetStepUp now
 *    succeeds.
 *
 * @tags: [requires_replication, requires_mongobridge, multiversion_incompatible]
 */

import {configureFailPoint, kDefaultWaitForFailPointTimeout} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("STARTUP2 nodes do not vote in elections", function () {
    const rst = new ReplSetTest({nodes: 3, useBridge: true});
    let primary;
    let candidate;
    let startup2Node;

    before(function () {
        rst.startSet();
        rst.initiate();

        primary = rst.getPrimary();
        const secondaryIdx = [0, 1, 2].filter((i) => rst.nodes[i] !== primary);
        const resyncIdx = secondaryIdx[0];
        const candidateIdx = secondaryIdx[1];
        candidate = rst.nodes[candidateIdx];

        // Restart a secondary with a clean dbpath so that it re-runs initial sync. It is an
        // existing member of the config, so it keeps its vote while in STARTUP2.
        startup2Node = rst.restart(
            rst.nodes[resyncIdx],
            {
                startClean: true,
                setParameter: {
                    "failpoint.initialSyncHangBeforeFinish": tojson({mode: "alwaysOn"}),
                },
            },
            undefined /* signal */,
            true /* wait */,
        );

        assert.commandWorked(
            startup2Node.adminCommand({
                waitForFailPoint: "initialSyncHangBeforeFinish",
                timesEntered: 1,
                maxTimeMS: kDefaultWaitForFailPointTimeout,
            }),
        );
    });

    it("election fails when the only reachable extra voter is in STARTUP2", function () {
        // Partition the candidate from the primary. The candidate can still reach the STARTUP2
        // node.
        candidate.disconnect(primary);

        // With the STARTUP2 node refusing to vote, the candidate's dry-run election has only its
        // own vote, short of the majority of the 3 voting members.
        assert.commandFailed(candidate.adminCommand({replSetStepUp: 1}));

        assert.eq(primary, rst.getPrimary(), "primary changed during the partition");
    });

    it("election succeeds once the STARTUP2 node finishes initial sync", function () {
        // Heal the partition and let the STARTUP2 node complete initial sync.
        candidate.reconnect(primary);
        rst.awaitReplication();

        configureFailPoint(startup2Node, "initialSyncHangBeforeFinish", {}, "off");

        assert.soon(
            () =>
                startup2Node.adminCommand({replSetGetStatus: 1}).myState ===
                ReplSetTest.State.SECONDARY,
            "node did not finish initial sync",
        );
        rst.awaitReplication();

        assert.soonNoExcept(() => {
            candidate.adminCommand({replSetStepUp: 1});
            return candidate === rst.getPrimary();
        }, "stepped-up node did not become primary");
    });

    after(function () {
        rst.stopSet();
    });
});

// Initiating a set with its full config (as production orchestrators do, unlike
// ReplSetTest.initiate(), which bootstraps a single-node set and reconfigures) makes every member
// a voter immediately, while all but the initiating node are still in initial sync. The first
// election must still succeed, or a set with chainingAllowed: false can never elect a primary:
// the members in STARTUP2 cannot finish initial sync without a primary to sync from.
describe("first election of a new replica set with voters in STARTUP2", function () {
    it("elects a primary when every other voter is in initial sync", function () {
        const failPoint = tojson({mode: "alwaysOn"});
        const rst2 = new ReplSetTest({nodes: 3});
        rst2.startSet({
            setParameter: {"failpoint.initialSyncHangBeforeFinish": failPoint},
        });

        const config = rst2.getReplSetConfig();
        config.settings = {chainingAllowed: false};
        assert.commandWorked(rst2.nodes[0].adminCommand({replSetInitiate: config}));

        // The non-initiating members adopt the config via heartbeats, enter STARTUP2, and hang
        // mid-initial-sync as voters.
        for (const node of [rst2.nodes[1], rst2.nodes[2]]) {
            assert.commandWorked(
                node.adminCommand({
                    waitForFailPoint: "initialSyncHangBeforeFinish",
                    timesEntered: 1,
                    maxTimeMS: kDefaultWaitForFailPointTimeout,
                }),
            );
        }

        assert.soon(
            () =>
                rst2.nodes[0].adminCommand({replSetGetStatus: 1}).myState ===
                ReplSetTest.State.PRIMARY,
            "no primary was elected while the other voters were in STARTUP2",
            rst2.timeoutMS,
        );

        for (const node of [rst2.nodes[1], rst2.nodes[2]]) {
            configureFailPoint(node, "initialSyncHangBeforeFinish", {}, "off");
        }
        rst2.awaitSecondaryNodes();
        assert.eq(rst2.nodes[0], rst2.getPrimary(), "node 0 did not remain primary");

        rst2.stopSet();
    });
});

// With initialSyncingNodesCanVote enabled, nodes in STARTUP2 do grant votes.
describe("initialSyncingNodesCanVote allows STARTUP2 nodes to vote", function () {
    it("STARTUP2 node votes in an election when the parameter is enabled", function () {
        const rst3 = new ReplSetTest({nodes: 3, useBridge: true});
        rst3.startSet();
        rst3.initiate();

        const primary = rst3.getPrimary();
        const secondaryIdx = [0, 1, 2].filter((i) => rst3.nodes[i] !== primary);
        const resyncIdx = secondaryIdx[0];
        const candidate = rst3.nodes[secondaryIdx[1]];

        // Restart a secondary with a clean dbpath so that it re-runs initial sync with its vote,
        // and enable initialSyncingNodesCanVote on it.
        const startup2Node = rst3.restart(
            rst3.nodes[resyncIdx],
            {
                startClean: true,
                setParameter: {
                    "failpoint.initialSyncHangBeforeFinish": tojson({mode: "alwaysOn"}),
                    "initialSyncingNodesCanVote": "true",
                },
            },
            undefined /* signal */,
            true /* wait */,
        );

        assert.commandWorked(
            startup2Node.adminCommand({
                waitForFailPoint: "initialSyncHangBeforeFinish",
                timesEntered: 1,
                maxTimeMS: kDefaultWaitForFailPointTimeout,
            }),
        );

        // Partition the candidate from the primary, as in the first scenario: its election needs
        // the STARTUP2 node's vote, which it grants because of the parameter.
        candidate.disconnect(primary);

        assert.soonNoExcept(() => {
            candidate.adminCommand({replSetStepUp: 1});
            return candidate === rst3.getPrimary();
        }, "stepped-up node did not become primary");

        // The deciding vote came from a node that is still in initial sync.
        const startup2NodeStatus = assert.commandWorked(
            startup2Node.adminCommand({replSetGetStatus: 1}),
        );
        assert.eq(
            ReplSetTest.State.STARTUP_2,
            startup2NodeStatus.myState,
            "node left STARTUP2 during the election",
        );
        assert(
            startup2NodeStatus.electionParticipantMetrics !== undefined,
            "STARTUP2 node did not record election participation",
            {electionParticipantMetrics: startup2NodeStatus.electionParticipantMetrics},
        );

        // Heal the partition, let the node finish initial sync, and bring the set back to a steady
        // state.
        candidate.reconnect(primary);
        configureFailPoint(startup2Node, "initialSyncHangBeforeFinish", {}, "off");
        assert.soon(
            () =>
                startup2Node.adminCommand({replSetGetStatus: 1}).myState ===
                ReplSetTest.State.SECONDARY,
            "node did not finish initial sync",
        );
        rst3.awaitReplication();

        rst3.stopSet();
    });
});
