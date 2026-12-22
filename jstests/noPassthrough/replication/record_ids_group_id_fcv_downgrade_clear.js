/**
 * Tests that an FCV downgrade crossing the recordIdsReplicated boundary clears a minted
 * 'local.replset.recordIdsGroupId' marker on every member that holds one: the marker document is
 * deleted atomically with the downgrade's first transitional write while the collection stays in
 * place for a later mint. While downgraded an election mints nothing, and upgrading back lets the
 * next election mint a fresh group.
 *
 * Regression coverage for a crash found by the concurrency primary-driven index builds suite.
 * On a primary, the setFCV downgrade writes the transitional document as a replicated write, and
 * while its op observer chain runs, the WriteUnitOfWork is not yet timestamped: the fencing
 * entry's timestamp is only assigned at commit. A clear dispatched on timestampedness alone then
 * took the unfenced shape and dropped the marker collection, and the drop fired a nested
 * onDropCollection notification inside the observer chain. Nested observer notifications are
 * forbidden on replicated writes by the ReservedTimes recursion invariant in op_observer.cpp, so
 * the primary aborted mid-downgrade and the suite's replica set fixture crashed.
 *
 * The cases share one replica set and run in order: each builds on the state left by the one
 * before it.
 *
 * @tags: [
 *   requires_replication,
 *   requires_persistence,
 *   runs_set_fcv,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const kGroupIdCollName = "replset.recordIdsGroupId";

function getGroupIdDoc(conn) {
    return conn.getDB("local").getCollection(kGroupIdCollName).findOne();
}

function groupIdCollExists(conn) {
    return conn.getDB("local").getCollectionInfos({name: kGroupIdCollName}).length > 0;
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

describe("Replicated RecordIds groupId clear at FCV downgrade", function () {
    before(function () {
        this.rst = new ReplSetTest({
            nodes: [{}, {}],
            nodeOptions: {setParameter: {featureFlagRecordIdsReplicated: true}},
        });
        this.rst.startSet();
        this.rst.initiate();
        this.node0 = this.rst.nodes[0];
        this.node1 = this.rst.nodes[1];
        assert.eq(this.rst.getPrimary(), this.node0);
    });

    after(function () {
        this.rst.stopSet();
    });

    it("mints at the first election, and the secondary joins in initial sync", function () {
        this.group0 = getGroupIdDoc(this.node0);
        assert(this.group0, "the first primary minted no groupId", {host: this.node0.host});
        assert.docEq(this.group0, getGroupIdDoc(this.node1), "the secondary did not join");

        // Elect the other node, which re-announces the group, so that the downgrade runs on it.
        this.rst.stepUp(this.node1);
        assert.eq(this.rst.getPrimary(), this.node1);
        assert.docEq(this.group0, getGroupIdDoc(this.node1));
    });

    it("clears both markers, fenced, at downgrade", function () {
        assert.commandWorked(
            this.node1.adminCommand({setFeatureCompatibilityVersion: lastLTSFCV, confirm: true}),
        );

        for (const node of [this.node0, this.node1]) {
            assert(groupIdCollExists(node), "a fenced clear must leave the collection in place", {
                host: node.host,
            });
            assert.eq(getGroupIdDoc(node), null, "downgrade must clear the marker", {
                host: node.host,
            });
        }
    });

    it("mints nothing at an election while downgraded", function () {
        this.rst.stepUp(this.node0);
        assert.eq(this.rst.getPrimary(), this.node0);
        const noop = getLastNewPrimaryNoop(this.node0);
        assert(!noop.o.recordIdsGroup, "a downgraded primary must not mint or announce", {noop});
        assert.eq(getGroupIdDoc(this.node0), null);
    });

    it("mints a fresh group at the first election after upgrading back", function () {
        assert.commandWorked(
            this.node0.adminCommand({setFeatureCompatibilityVersion: latestFCV, confirm: true}),
        );

        this.rst.stepUp(this.node1);
        assert.eq(this.rst.getPrimary(), this.node1);

        const noop = getLastNewPrimaryNoop(this.node1);
        const group = noop.o.recordIdsGroup;
        assert(group, "no recordIdsGroup announced after upgrading back", {noop});
        // The fresh mint is founded at its own new-primary no-op and bears no relation to the
        // group the downgrade dissolved.
        assert.docEq({ts: noop.ts, t: noop.t}, group.foundingOpTime);
        assert.neq(tojson(this.group0.groupId), tojson(group.groupId));
    });
});
