/**
 * Tests $persistedStats through mongos.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import * as PersistentSamplesUtils from "jstests/libs/query/persistent_samples_utils.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("$persistedStats on a sharded cluster", function () {
    before(function () {
        this.st = new ShardingTest({
            shards: 2,
            rs: {
                nodes: 1,
                setParameter: {
                    featureFlagPersistentStats: true,
                    internalQueryEnablePersistentNDVStats: true,
                },
            },
            other: {
                mongosOptions: {setParameter: {featureFlagPersistentStats: true}},
            },
        });
        this.dbName = jsTestName();
        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: this.dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );
        this.db = this.st.s.getDB(this.dbName);

        this.shardDbs = [this.st.rs0, this.st.rs1].map((rs) => rs.getPrimary().getDB(this.dbName));
        this.shardNames = [this.st.shard0.shardName, this.st.shard1.shardName];

        // Shards the collection on '_id' and leaves one chunk on each shard.
        this.shardAndSplit = (collName) => {
            const ns = this.dbName + "." + collName;
            assert.commandWorked(
                this.db[collName].insertMany(Array.from({length: 20}, (_, i) => ({_id: i - 10}))),
            );
            assert.commandWorked(this.st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
            assert.commandWorked(this.st.s.adminCommand({split: ns, middle: {_id: 0}}));
            assert.commandWorked(
                this.st.s.adminCommand({
                    moveChunk: ns,
                    find: {_id: 0},
                    to: this.st.shard1.shardName,
                    _waitForDelete: true,
                }),
            );
        };

        this.analyzeSamplesOnShard = (i, collName) =>
            assert.commandWorked(
                PersistentSamplesUtils.analyzeWithSampleSize(this.shardDbs[i], collName, 10),
            );
        this.samplePagesOnShard = (i, collName) => {
            const uuid = PersistentSamplesUtils.getCollUUID(this.shardDbs[i], collName);
            return PersistentSamplesUtils.getSamplesColl(this.shardDbs[i])
                .find(PersistentSamplesUtils.getSampleLookupFilter(uuid))
                .sort({_id: 1})
                .toArray();
        };

        this.fieldStatsOnShard = (i, collName) => {
            const uuid = PersistentSamplesUtils.getCollUUID(this.shardDbs[i], collName);
            return this.shardDbs[i]
                .getCollection("system.stats.fieldStats")
                .find()
                .sort({_id: 1})
                .toArray()
                .filter((doc) => doc._id.split("|")[1] === uuid) // _id is "<version>|<uuid>|..."
                .map((doc) => ({...doc, shardName: this.shardNames[i]}));
        };

        this.runStage = (collName, statType, spec = {}, ...stages) =>
            this.db[collName]
                .aggregate([
                    {$persistedStats: {statType, ...spec}},
                    ...stages,
                    {$sort: {_id: 1, shardName: 1}},
                ])
                .toArray();

        this.collName = "all";
        assert.commandWorked(this.db.createCollection(this.collName));
        this.shardAndSplit(this.collName);
        this.analyzeSamplesOnShard(0, this.collName);
        this.analyzeSamplesOnShard(1, this.collName);
    });

    after(function () {
        this.st?.stop();
    });

    it("rejects when targetedShard is not set through mongos", function () {
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: this.collName,
                pipeline: [{$persistedStats: {statType: "samples"}}],
                cursor: {},
            }),
            ErrorCodes.InvalidOptions,
        );
    });

    it("returns only the targeted shard's pages", function () {
        for (const i of [0, 1]) {
            assert.eq(
                this.runStage(this.collName, "samples", {targetedShard: this.shardNames[i]}),
                this.samplePagesOnShard(i, this.collName),
            );
        }
    });

    it("succeeds when one shard has no chunks", function () {
        assert.commandWorked(
            this.st.s.adminCommand({shardCollection: this.dbName + ".one", key: {_id: 1}}),
        );
        assert.commandWorked(
            this.db.one.insertMany(Array.from({length: 10}, (_, i) => ({_id: i - 10}))),
        );
        this.analyzeSamplesOnShard(0, "one");
        assert.eq(
            this.runStage("one", "samples", {targetedShard: this.shardNames[0]}),
            this.samplePagesOnShard(0, "one"),
        );
        assert.eq(this.runStage("one", "samples", {targetedShard: this.shardNames[1]}), []);
    });

    it("applies a downstream $match", function () {
        for (const i of [0, 1]) {
            assert.eq(
                this.runStage(
                    this.collName,
                    "samples",
                    {targetedShard: this.shardNames[i]},
                    {$match: {pageNo: 0}},
                ).length,
                1,
            );
            assert.eq(
                this.runStage(
                    this.collName,
                    "samples",
                    {targetedShard: this.shardNames[i]},
                    {$match: {pageNo: 1}},
                ).length,
                0,
            );
        }
    });

    it("reads the sample of an unsharded collection through mongos", function () {
        // An unsharded collection lives on the database primary, which is shard0.
        assert.commandWorked(
            this.db.unsharded.insertMany(Array.from({length: 10}, (_, i) => ({_id: i}))),
        );
        this.analyzeSamplesOnShard(0, "unsharded");
        const expected = this.samplePagesOnShard(0, "unsharded");
        assert.gt(expected.length, 0);

        // targetedShard is required whenever it is run through mongos
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: "unsharded",
                pipeline: [{$persistedStats: {statType: "samples"}}],
                cursor: {},
            }),
            ErrorCodes.InvalidOptions,
        );
        assert.eq(
            this.runStage("unsharded", "samples", {targetedShard: this.shardNames[0]}),
            expected,
        );
        assert.eq(this.runStage("unsharded", "samples", {targetedShard: this.shardNames[1]}), []);
    });

    it("reads the field stats of an unsharded collection through mongos", function () {
        assert.commandWorked(
            this.db.fsUnsharded.insertMany(Array.from({length: 10}, (_, i) => ({_id: i, a: i}))),
        );
        assert.commandWorked(
            this.db.runCommand({analyze: "fsUnsharded", statType: "fieldStats", key: "a"}),
        );
        const expected = this.fieldStatsOnShard(0, "fsUnsharded");
        assert.eq(expected.length, 1);

        assert.eq(this.runStage("fsUnsharded", "fieldStats"), expected);
        assert.eq(
            this.runStage("fsUnsharded", "fieldStats", {targetedShard: this.shardNames[0]}),
            expected,
        );
        assert.eq(
            this.runStage("fsUnsharded", "fieldStats", {targetedShard: this.shardNames[1]}),
            [],
        );

        assert.eq(
            this.runStage(
                "fsUnsharded",
                "fieldStats",
                {},
                {$match: {shardName: this.shardNames[0]}},
            ),
            expected,
        );
        assert.eq(
            this.runStage(
                "fsUnsharded",
                "fieldStats",
                {},
                {$match: {shardName: this.shardNames[1]}},
            ),
            [],
        );
    });

    it("rejects an empty view over a sharded collection", function () {
        assert.commandWorked(this.db.createView("emptyView", this.collName, []));
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: "emptyView",
                pipeline: [
                    {$persistedStats: {statType: "samples", targetedShard: this.shardNames[0]}},
                ],
                cursor: {},
            }),
            ErrorCodes.CommandNotSupportedOnView,
        );
    });

    it("does not require targetedShard when accessing a shard directly", function () {
        assert.gt(
            this.shardDbs[0][this.collName]
                .aggregate([{$persistedStats: {statType: "samples"}}, {$sort: {_id: 1}}])
                .toArray().length,
            0,
        );
    });

    it("returns no field stats for a sharded collection", function () {
        // TODO SERVER-133119: once fieldStats supports sharded collections, expect shard-specific stats
        assert.eq(this.runStage(this.collName, "fieldStats"), []);
    });

    it("returns nothing for a nonexistent collection through mongos", function () {
        assert.eq(this.runStage("noSuchColl", "samples", {targetedShard: this.shardNames[0]}), []);
    });
});
