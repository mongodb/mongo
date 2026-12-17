/**
 * Tests the $persistedStats agg stage.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import * as PersistentSamplesUtils from "jstests/libs/query/persistent_samples_utils.js";
import {getAggPlanStage} from "jstests/libs/query/analyze_plan.js";

describe("$persistedStats", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: true,
                internalQueryEnablePersistentNDVStats: true,
            },
        });
        this.db = this.conn.getDB("test");
        this.coll = this.db[jsTestName()];
        assert.commandWorked(this.coll.insertMany(Array.from({length: 20}, (_, i) => ({a: i}))));
        this.samplesColl = PersistentSamplesUtils.getSamplesColl(this.db);
        this.run = (pipeline) => this.coll.aggregate(pipeline).toArray();
    });

    after(function () {
        if (this.conn) {
            MongoRunner.stopMongod(this.conn);
        }
    });

    it("returns nothing when no samples exist", function () {
        PersistentSamplesUtils.assertNoSamplesColl(this.db);
        assert.eq(this.run([{$persistedStats: {statType: "samples"}}]), []);
    });

    it("returns the raw pages of the sample collection", function () {
        assert.commandWorked(
            PersistentSamplesUtils.analyzeWithSampleSize(this.db, this.coll.getName(), 10),
        );
        const expected = this.samplesColl.find().sort({_id: 1}).toArray();
        assert.eq(expected.length, 1);
        assert.eq(
            this.run([{$persistedStats: {statType: "samples"}}, {$sort: {_id: 1}}]),
            expected,
        );
    });

    it("applies a downstream $match", function () {
        const filter = {pageNo: 0};
        assert.eq(
            this.run([
                {$persistedStats: {statType: "samples"}},
                {$match: filter},
                {$sort: {_id: 1}},
            ]),
            this.samplesColl.find(filter).sort({_id: 1}).toArray(),
        );
    });

    it("folds a downstream $match in explain", function () {
        const explain = this.coll
            .explain()
            .aggregate([{$persistedStats: {statType: "samples"}}, {$match: {pageNo: 0}}]);
        const stage = getAggPlanStage(explain, "$persistedStats");
        assert.neq(stage, null, "stage missing from explain", {explain});
        assert.eq(stage.$persistedStats?.match, {pageNo: 0}, {explain});
    });

    it("must be the first stage", function () {
        assert.throws(() => this.run([{$match: {}}, {$persistedStats: {statType: "samples"}}]));
    });

    it("rejects non-empty view", function () {
        const viewName = jsTestName() + "_nonEmptyView";
        assert.commandWorked(this.db.createView(viewName, this.coll.getName(), [{$match: {a: 0}}]));
        assert.throws(() =>
            this.db[viewName].aggregate([{$persistedStats: {statType: "samples"}}]),
        );
    });

    it("rejects an empty view", function () {
        const viewName = jsTestName() + "_emptyView";
        assert.commandWorked(this.db.createView(viewName, this.coll.getName(), []));
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: viewName,
                pipeline: [{$persistedStats: {statType: "samples"}}],
                cursor: {},
            }),
            ErrorCodes.CommandNotSupportedOnView,
        );
    });

    it("returns every page of a multi-page sample", function () {
        const collName = jsTestName() + "_paged";
        // 16MB sample takes 2 pages
        const docs = PersistentSamplesUtils.makeDocsOfTotalSize(1000, 16 * 1024 * 1024);
        assert.commandWorked(this.db[collName].insertMany(docs));
        assert.commandWorked(
            PersistentSamplesUtils.analyzeWithSampleSize(this.db, collName, docs.length),
        );

        // filter for only this sample
        const uuid = PersistentSamplesUtils.getCollUUID(this.db, collName);
        const expected = this.samplesColl
            .find(PersistentSamplesUtils.getSampleLookupFilter(uuid))
            .sort({_id: 1})
            .toArray();
        assert.eq(expected.length, 2);

        const run = (stages) =>
            this.db[collName]
                .aggregate([{$persistedStats: {statType: "samples"}}, ...stages])
                .toArray();
        assert.eq(run([{$sort: {_id: 1}}]), expected);
        assert.eq(run([{$match: {pageNo: 1}}]), [expected[1]]);
    });

    describe("fieldStats", function () {
        it("returns nothing when no stats exist", function () {
            assert.eq(this.run([{$persistedStats: {statType: "fieldStats"}}]), []);
        });

        it("returns only the stats for the given collection", function () {
            const other = this.db[jsTestName() + "_other"];
            assert.commandWorked(other.insert({a: 1}));
            assert.commandWorked(
                this.db.runCommand({
                    analyze: this.coll.getName(),
                    statType: "fieldStats",
                    key: "a",
                }),
            );
            assert.commandWorked(
                this.db.runCommand({
                    analyze: this.coll.getName(),
                    statType: "compoundNdv",
                    key: ["a", "_id"],
                }),
            );
            assert.commandWorked(
                this.db.runCommand({analyze: other.getName(), statType: "fieldStats", key: "a"}),
            );

            const uuid = PersistentSamplesUtils.getCollUUID(this.db, this.coll.getName());
            const expected = this.db
                .getCollection("system.stats.fieldStats")
                .find()
                .sort({_id: 1})
                .toArray()
                .filter((doc) => doc._id.split("|")[1] === uuid); // _id is "<version>|<uuid>|..."

            assert.eq(expected.length, 2);
            assert.eq(
                this.run([{$persistedStats: {statType: "fieldStats"}}, {$sort: {_id: 1}}]),
                expected,
            );
        });
    });
});
