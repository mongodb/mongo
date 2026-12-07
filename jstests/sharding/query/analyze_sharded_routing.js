/**
 * Tests the mongos-side behavior of the 'analyze' command on sharded clusters:
 * routing, sample locality, and shard error propagation.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    getCollUUID,
    getSampleLookupFilter,
    getSamplesColl,
    sampleDocFieldNames,
} from "jstests/libs/query/persistent_samples_utils.js";
import {findChunksUtil} from "jstests/sharding/libs/find_chunks_util.js";

const kCollName = "coll";

let st;
let mongos;
let shardConns;

before(function () {
    st = new ShardingTest({
        shards: 2,
        mongos: 1,
        rs: {nodes: 1},
    });
    st.stopBalancer();
    mongos = st.s;
    shardConns = [st.shard0, st.shard1];
});

after(function () {
    st.stop();
});

function setupDb(dbName, primaryShard = st.shard0.shardName) {
    assert.commandWorked(mongos.adminCommand({enableSharding: dbName, primaryShard: primaryShard}));
    return mongos.getDB(dbName);
}

function nssOf(db, collName = kCollName) {
    return `${db.getName()}.${collName}`;
}

function shardAcrossBothShards(db, collName = kCollName) {
    st.shardColl(collName, {_id: 1}, {_id: 0}, {_id: 0}, db.getName(), true);
}

function sampleFilter(db, collName = kCollName) {
    return getSampleLookupFilter(getCollUUID(db, collName));
}

function samplePageCount(shardConn, dbName, filter) {
    return getSamplesColl(shardConn.getDB(dbName)).countDocuments(filter);
}

function assertSampleOnShards(db, expected, collName = kCollName) {
    const filter = sampleFilter(db, collName);
    shardConns.forEach((shardConn, i) => {
        const count = samplePageCount(shardConn, db.getName(), filter);
        if (expected[i]) {
            assert.gt(count, 0, "expected a persisted sample on shard", {
                shard: i,
                collName,
            });
        } else {
            assert.eq(0, count, "expected no persisted sample on shard", {
                shard: i,
                collName,
            });
        }
    });
}

function failAnalyzeOn(shardConn) {
    return configureFailPoint(shardConn, "failCommand", {
        failCommands: ["analyze"],
        errorCode: ErrorCodes.InternalError,
        // Requests from mongos are sent on an internal client.
        failInternalCommands: true,
    });
}

function countSamplePagesCreatedAfter(shardConn, dbName, filter, timestamp) {
    return getSamplesColl(shardConn.getDB(dbName)).countDocuments({
        ...filter,
        [sampleDocFieldNames.createdAtField]: {$gte: timestamp},
    });
}

describe("analyze on a sharded collection", function () {
    it("fans out to every shard that owns a chunk", function () {
        const db = setupDb(jsTestName() + "_fanout");
        shardAcrossBothShards(db);
        assert.commandWorked(
            db[kCollName].insertMany([
                {_id: -2, a: -2},
                {_id: -1, a: -1},
                {_id: 1, a: 1},
                {_id: 2, a: 2},
            ]),
        );
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        assertSampleOnShards(db, [true, true]);
    });

    it("does not contact a shard that owns no chunks", function () {
        const db = setupDb(jsTestName() + "_singleChunk");
        st.shardColl(kCollName, {_id: 1}, false, false, db.getName());
        const chunk = findChunksUtil.findOneChunkByNs(mongos.getDB("config"), nssOf(db));
        assert.neq(null, chunk, "expected a chunk", {nss: nssOf(db)});
        assert.eq(st.shard0.shardName, chunk.shard);
        assert.commandWorked(db[kCollName].insertOne({_id: 1, a: 1}));
        const fp = failAnalyzeOn(st.shard1);
        try {
            assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        } finally {
            fp.off();
        }
        assertSampleOnShards(db, [true, false]);
    });

    it("keeps samples shard-local and invisible through mongos", function () {
        const db = setupDb(jsTestName() + "_shardLocal");
        shardAcrossBothShards(db);
        assert.commandWorked(
            db[kCollName].insertMany([
                {_id: -1, a: 1},
                {_id: 1, a: 2},
            ]),
        );
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        const filter = sampleFilter(db);
        assert.gt(samplePageCount(st.shard0, db.getName(), filter), 0);
        assert.gt(samplePageCount(st.shard1, db.getName(), filter), 0);
        // The samples collection is untracked, so mongos only proxies the DB primary shard.
        assert.eq(
            samplePageCount(st.shard0, db.getName(), filter),
            getSamplesColl(db).countDocuments(filter),
        );
    });

    // TODO SERVER-124354: cover chunk migrations leaving stale samples on the donor.
});

describe("analyze on an unsharded collection", function () {
    it("targets only the DB primary shard for an untracked collection", function () {
        const db = setupDb(jsTestName() + "_untracked");
        // createUnsplittableCollection always tracks; untrack so mongos routes it as untracked.
        assert.commandWorked(db.runCommand({createUnsplittableCollection: kCollName}));
        assert.commandWorked(db.adminCommand({untrackUnshardedCollection: nssOf(db)}));
        assert.commandWorked(db[kCollName].insertOne({_id: 1, a: 1}));
        const fp = failAnalyzeOn(st.shard1);
        try {
            assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        } finally {
            fp.off();
        }
        assertSampleOnShards(db, [true, false]);
    });

    it("targets the owning shard, not the DB primary, for a tracked unsplittable collection", function () {
        const db = setupDb(jsTestName() + "_unsplittable");
        assert.commandWorked(
            db.runCommand({
                createUnsplittableCollection: kCollName,
                dataShard: st.shard1.shardName,
            }),
        );
        assert.commandWorked(db[kCollName].insertOne({_id: 1, a: 1}));
        const fp = failAnalyzeOn(st.shard0);
        try {
            assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        } finally {
            fp.off();
        }
        assertSampleOnShards(db, [false, true]);
    });

    it("follows the DB primary across movePrimary", function () {
        const dbName = jsTestName() + "_movePrimary";
        const db = setupDb(dbName, st.shard0.shardName);
        assert.commandWorked(db.runCommand({createUnsplittableCollection: kCollName}));
        assert.commandWorked(db.adminCommand({untrackUnshardedCollection: nssOf(db)}));
        assert.commandWorked(db[kCollName].insertOne({_id: 1, a: 1}));
        const preMoveFilter = sampleFilter(db);
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        assert.gt(samplePageCount(st.shard0, dbName, preMoveFilter), 0);
        assert.commandWorked(mongos.adminCommand({movePrimary: dbName, to: st.shard1.shardName}));
        const before = new Date();
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        const postMoveFilter = sampleFilter(db);
        assert.gt(
            countSamplePagesCreatedAfter(st.shard1, dbName, postMoveFilter, before),
            0,
            "expected the new sample on the new primary",
        );
        assert.eq(
            0,
            countSamplePagesCreatedAfter(st.shard0, dbName, postMoveFilter, before),
            "expected no new sample on the old primary",
        );
    });

    it("targets the new owner after unshardCollection", function () {
        const dbName = jsTestName() + "_unshard";
        const db = setupDb(dbName, st.shard0.shardName);
        shardAcrossBothShards(db);
        assert.commandWorked(
            db[kCollName].insertMany([
                {_id: -1, a: 1},
                {_id: 1, a: 2},
            ]),
        );
        const preUnshardFilter = sampleFilter(db);
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        assertSampleOnShards(db, [true, true]);
        assert.commandWorked(
            mongos.adminCommand({unshardCollection: nssOf(db), toShard: st.shard1.shardName}),
        );
        const before = new Date();
        assert.commandWorked(db.runCommand({analyze: kCollName, statType: "sample"}));
        const postUnshardFilter = sampleFilter(db);
        assert.gt(
            countSamplePagesCreatedAfter(st.shard1, dbName, postUnshardFilter, before),
            0,
            "expected the new sample on the new owner",
        );
        assert.eq(
            0,
            countSamplePagesCreatedAfter(st.shard0, dbName, postUnshardFilter, before),
            "expected no new sample on the old owner",
        );
        // Samples on former owners are stale but remain until FCV downgrade or collection drop.
        assert.gt(samplePageCount(st.shard0, dbName, preUnshardFilter), 0);
    });
});

describe("analyze error propagation through mongos", function () {
    it("fails the whole command if any targeted shard fails", function () {
        const db = setupDb(jsTestName() + "_shardFailure");
        shardAcrossBothShards(db);
        assert.commandWorked(db[kCollName].insertMany([{_id: -1}, {_id: 1}]));
        const fp = failAnalyzeOn(st.shard1);
        try {
            assert.commandFailedWithCode(
                db.runCommand({analyze: kCollName, statType: "sample"}),
                ErrorCodes.InternalError,
            );
        } finally {
            fp.off();
        }
    });

    it("surfaces a write concern error from a targeted shard", function () {
        const db = setupDb(jsTestName() + "_wcError");
        shardAcrossBothShards(db);
        assert.commandWorked(db[kCollName].insertMany([{_id: -1}, {_id: 1}]));
        const fp = configureFailPoint(st.shard1, "failCommand", {
            failCommands: ["analyze"],
            failInternalCommands: true,
            writeConcernError: {
                code: NumberInt(ErrorCodes.WriteConcernTimeout),
                codeName: "WriteConcernTimeout",
                errmsg: "injected write concern error",
                errInfo: {wtimeout: true, writeConcern: {w: "majority", wtimeout: 1}},
            },
        });
        try {
            const res = db.runCommand({analyze: kCollName, statType: "sample"});
            assert.eq(1, res.ok, "expected ok:1", {res});
            assert(res.writeConcernError, "expected writeConcernError", {res});
            assert.eq(
                NumberInt(ErrorCodes.WriteConcernTimeout),
                res.writeConcernError.code,
                "unexpected WC error",
                {res},
            );
            assert(
                res.writeConcernError.errmsg.includes("injected write concern error"),
                "expected the shard's error message",
                {res},
            );
        } finally {
            fp.off();
        }
    });
});
