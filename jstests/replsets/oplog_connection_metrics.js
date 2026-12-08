/**
 * Tests that losing the oplog fetching connection is tracked in serverStatus under
 * metrics.repl.network.oplogConnectionResets and metrics.repl.network.oplogConnectionDisconnectedMillis,
 * both for steady-state replication and during initial sync.
 *
 * @tags: [
 *   requires_replication,
 *   requires_mongobridge,
 *   multiversion_incompatible,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

// serverStatus counters may be reported as NumberLong, so coerce to a JS number for comparisons.
function num(x) {
    return x instanceof NumberLong ? x.toNumber() : Number(x);
}

function oplogConnectionMetrics(conn) {
    const net = assert.commandWorked(conn.adminCommand({serverStatus: 1})).metrics.repl.network;
    return {
        resets: num(net.oplogConnectionResets),
        disconnectedMillis: num(net.oplogConnectionDisconnectedMillis),
    };
}

// Disconnects 'node' from 'source' and waits for the node to notice the lost oplog fetching
// connection.
function disconnectAndWaitForReset(node, source, before, msg) {
    node.disconnect(source);
    assert.soon(() => {
        const m = oplogConnectionMetrics(node);
        return m.resets > before.resets && m.disconnectedMillis > before.disconnectedMillis;
    }, msg);
}

// After the connection is restored, assert that there is exactly one reset and that additional
// events don't increment the count.
function assertOneResetAndSettledMetrics(node, before, progress) {
    progress();
    const after = oplogConnectionMetrics(node);
    assert.eq(after.resets, before.resets + 1, "one outage should be one reset", {before, after});
    progress();
    assert.eq(oplogConnectionMetrics(node), after);
}

const initialSyncDocsToClone = 1000;

describe("oplog connection metrics", function () {
    let rst;
    let primary;
    let secondary;
    let otherSecondary;
    let coll;

    before(function () {
        // Three nodes so the primary keeps a majority while one secondary is cut off, and no
        // chaining so the cut-off secondary can only sync from the primary.
        rst = new ReplSetTest({
            useBridge: true,
            nodes: [{}, {rsConfig: {priority: 0}}, {rsConfig: {priority: 0}}],
            settings: {chainingAllowed: false},
        });
        rst.startSet();
        rst.initiate();
        rst.awaitSecondaryNodes();
        primary = rst.getPrimary();
        [secondary, otherSecondary] = rst.getSecondaries();
        coll = primary.getDB(jsTestName()).coll;
    });

    after(function () {
        if (rst) {
            rst.stopSet();
        }
    });

    it("counts one reset and accrues downtime while the sync source is unreachable", function () {
        const primaryBefore = oplogConnectionMetrics(primary);
        const secondaryBefore = oplogConnectionMetrics(secondary);
        const otherBefore = oplogConnectionMetrics(otherSecondary);

        disconnectAndWaitForReset(
            secondary,
            primary,
            secondaryBefore,
            "secondary should record a reset and accrue disconnected time",
        );

        secondary.reconnect(primary);
        // A w:3 write completes only once the cut-off secondary is fetching again.
        let id = 0;
        assertOneResetAndSettledMetrics(secondary, secondaryBefore, () =>
            assert.commandWorked(coll.insert({_id: id++}, {writeConcern: {w: 3}})),
        );

        // Nodes whose oplog connection was never lost are unaffected.
        assert.eq(oplogConnectionMetrics(primary), primaryBefore);
        assert.eq(oplogConnectionMetrics(otherSecondary), otherBefore);

        assert.commandWorked(primary.getDB(jsTestName()).dropDatabase());
    });

    it("counts one reset and accrues downtime when the initial sync connection drops", function () {
        const bulk = coll.initializeUnorderedBulkOp();
        for (let i = 0; i < initialSyncDocsToClone; ++i) {
            bulk.insert({_id: i, padding: "x".repeat(1024)});
        }
        assert.commandWorked(bulk.execute());

        const initialSyncNode = rst.add({rsConfig: {priority: 0}});
        // Hang the collection cloner halfway through cloning.
        const hangCloner = configureFailPoint(
            initialSyncNode,
            "initialSyncHangDuringCollectionClone",
            {namespace: jsTestName() + ".coll", numDocsToClone: initialSyncDocsToClone / 2},
        );

        rst.reInitiate();
        rst.waitForState(initialSyncNode, ReplSetTest.State.STARTUP_2);
        hangCloner.wait();

        const initialSyncBefore = oplogConnectionMetrics(initialSyncNode);
        disconnectAndWaitForReset(
            initialSyncNode,
            primary,
            initialSyncBefore,
            "initial syncing node should record a reset and accrue disconnected time",
        );

        initialSyncNode.reconnect(primary);
        hangCloner.off();
        rst.awaitSecondaryNodes(undefined, [initialSyncNode]);
        assertOneResetAndSettledMetrics(initialSyncNode, initialSyncBefore, () => {
            assert.commandWorked(coll.insert({padding: "settled"}));
            rst.awaitReplication();
        });

        assert.commandWorked(primary.getDB(jsTestName()).dropDatabase());
    });
});
