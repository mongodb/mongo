/**
 * Tests that a groupless primary mints a Replicated RecordIds groupId at election, announcing it
 * in the new-primary no-op together with its foundingOpTime (the no-op's own OpTime), and that a
 * primary already holding a groupId re-announces it on later elections, including after a restart.
 *
 * The cases share one replica set and run in order: each builds on the elections before it.
 *
 * @tags: [
 *   featureFlagRecordIdsReplicated,
 *   requires_persistence,
 * ]
 */
import {restartGroupless} from "jstests/libs/collection_write_path/replicated_record_ids_utils.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const kGroupIdCollName = "replset.recordIdsGroupId";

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

function getGroupIdDoc(conn) {
    return conn.getDB("local").getCollection(kGroupIdCollName).findOne();
}

function announcedGroup(noop) {
    const group = noop.o.recordIdsGroup;
    assert(group, "no recordIdsGroup announced", {noop});
    assert(group.hasOwnProperty("groupId"), "no groupId announced", {noop});
    assert(group.hasOwnProperty("foundingOpTime"), "no foundingOpTime announced", {noop});
    return {groupId: group.groupId, foundingOpTime: group.foundingOpTime};
}

function opTimeOf(entry) {
    return {ts: entry.ts, t: entry.t};
}

function assertHoldsGroup(conn, group) {
    const doc = getGroupIdDoc(conn);
    assert(doc, "node holds no groupId", {host: conn.host});
    assert.docEq({_id: "recordIdsGroupId", ...group}, doc);
}

describe("Replicated RecordIds groupId mint and announcement at election", function () {
    before(function () {
        // Only node 0 is electable until the last case, so every election before it is node 0's.
        this.rst = new ReplSetTest({nodes: [{}, {rsConfig: {priority: 0}}]});
        this.rst.startSet();
        this.rst.initiate();
        this.rst.awaitReplication();
        this.electable = this.rst.nodes[0];
        this.secondary = this.rst.nodes[1];
        assert.eq(this.rst.getPrimary(), this.electable);
    });

    after(function () {
        this.rst.stopSet();
    });

    it("mints a groupId founded at the first new-primary no-op's OpTime", function () {
        this.firstNoop = getLastNewPrimaryNoop(this.electable);
        this.mintedGroup = announcedGroup(this.firstNoop);
        assert.docEq(opTimeOf(this.firstNoop), this.mintedGroup.foundingOpTime);
        assertHoldsGroup(this.electable, this.mintedGroup);
    });

    it("re-announces the held groupId when re-elected", function () {
        const node = this.electable;
        assert.commandWorked(
            node.adminCommand({replSetStepDown: ReplSetTest.kForeverSecs, force: true}),
        );
        this.rst.awaitSecondaryNodes(null, [node]);
        assert.commandWorked(node.adminCommand({replSetFreeze: 0}));
        // There is no primary to wait on, since the only electable node just stepped down.
        this.rst.stepUp(node, {awaitReplicationBeforeStepUp: false});

        const noop = getLastNewPrimaryNoop(node);
        assert.gt(timestampCmp(noop.ts, this.firstNoop.ts), 0);
        assert.docEq(this.mintedGroup, announcedGroup(noop));
        assertHoldsGroup(node, this.mintedGroup);
        this.lastNoop = noop;
    });

    it("replicates the announcement verbatim", function () {
        // The secondary joined after the first election, so check the re-announcement instead.
        this.rst.awaitReplication();
        const replicated = this.secondary.getDB("local").oplog.rs.findOne({ts: this.lastNoop.ts});
        assert(replicated, "the new-primary no-op did not replicate", {noop: this.lastNoop});
        assert.docEq(this.lastNoop.o, replicated.o);
    });

    it("re-announces the persisted groupId after a restart", function () {
        this.electable = this.rst.restart(this.electable);
        // The test fixture disables election timeouts, so elect the restarted node explicitly.
        this.rst.stepUp(this.electable, {awaitReplicationBeforeStepUp: false});
        assert.eq(this.rst.getPrimary(), this.electable);

        const noop = getLastNewPrimaryNoop(this.electable);
        assert.gt(timestampCmp(noop.ts, this.lastNoop.ts), 0);
        assert.docEq(this.mintedGroup, announcedGroup(noop));
        assertHoldsGroup(this.electable, this.mintedGroup);
    });

    it("re-founds the group when a groupless secondary is elected", function () {
        // The secondary joined the group in its initial sync. Oplog application never acquires a
        // groupId, so once the secondary loses its own it stays groupless and mints when elected.
        assertHoldsGroup(this.secondary, this.mintedGroup);
        this.secondary = restartGroupless(this.rst, this.secondary);
        this.rst.awaitSecondaryNodes(null, [this.secondary]);
        assert.eq(getGroupIdDoc(this.secondary), null, "secondary unexpectedly holds a groupId");

        const config = this.rst.getReplSetConfigFromNode();
        config.members[1].priority = 1;
        config.version++;
        assert.commandWorked(this.rst.getPrimary().adminCommand({replSetReconfig: config}));
        this.rst.awaitReplication();
        this.rst.stepUp(this.secondary);

        const noop = getLastNewPrimaryNoop(this.secondary);
        const group = announcedGroup(noop);
        assert.docEq(opTimeOf(noop), group.foundingOpTime);
        assert.neq(tojson(this.mintedGroup.groupId), tojson(group.groupId));
        assertHoldsGroup(this.secondary, group);
    });
});
