/**
 * Tests that $rankFusion running against a view inside a $lookup subpipeline applies the view to
 * every input pipeline.
 *
 * @tags: [
 *   requires_fcv_82,
 *   do_not_wrap_aggregations_in_facets,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {assertIfLocalForeignFieldNotAllowedInHybridSearchLookup} from "jstests/with_mongot/e2e_lib/search_e2e_utils.js";

const collName = jsTestName();
const viewColl = db.getCollection(collName + "_view_source");
const viewName = collName + "_filtered";
const skipViewName = collName + "_skip_view";
const localColl = db.getCollection(collName + "_lookup_local");

const isMultiversion = Boolean(TestData.multiversionBinVersion);

describe("$rankFusion on a view through a $lookup subpipeline", function () {
    let originalPlanCacheDisabled;

    before(function () {
        viewColl.drop();
        localColl.drop();
        assert.commandWorkedOrFailedWithCode(db.runCommand({drop: viewName}), [
            ErrorCodes.NamespaceNotFound,
        ]);

        assert.commandWorked(
            viewColl.insertMany([
                {_id: 1, a: 1, k: 1},
                {_id: 2, a: 2, k: 1},
            ]),
        );
        assert.commandWorked(localColl.insert({_id: 0, k: 1}));
        // The view keeps only a: 1, so _id 2 must never appear through it.
        assert.commandWorked(db.createView(viewName, viewColl.getName(), [{$match: {a: 1}}]));
        // A non-idempotent pipeline ($skip) makes it detectable when the view is applied more than
        // once or not at all.
        assert.commandWorked(
            db.createView(skipViewName, viewColl.getName(), [{$sort: {_id: 1}}, {$skip: 1}]),
        );

        // Keep the plan cache out of the picture so the lookup always resolves the view fresh.
        originalPlanCacheDisabled = assert.commandWorked(
            db.adminCommand({getParameter: 1, internalQueryDisablePlanCache: 1}),
        ).internalQueryDisablePlanCache;
        assert.commandWorked(
            db.adminCommand({setParameter: 1, internalQueryDisablePlanCache: true}),
        );
    });

    after(function () {
        viewColl.drop();
        localColl.drop();
        assert.commandWorked(db.runCommand({drop: viewName}));
        assert.commandWorked(db.runCommand({drop: skipViewName}));
        assert.commandWorked(
            db.adminCommand({
                setParameter: 1,
                internalQueryDisablePlanCache: originalPlanCacheDisabled,
            }),
        );
    });

    it("aggregate on the view applies the view's $match to every input pipeline", function () {
        const results = db[viewName].aggregate([rf2]).toArray();
        assert.eq(results.map((doc) => doc._id).sort(), [1], tojson(results));
    });

    it("$unionWith the view applies the view's $match to every input pipeline", function () {
        const results = localColl
            .aggregate([{$match: {_id: -1}}, {$unionWith: {coll: viewName, pipeline: [rf2]}}])
            .toArray();
        assert.eq(results.map((doc) => doc._id).sort(), [1], tojson(results));
    });

    it("$lookup lf/ff with a single-input $rankFusion applies the view's $match", function () {
        if (isMultiversion) {
            jsTest.log.info("Skipping lf/ff case on multiversion fixture", {
                reason: "direct-to-shard explains default last-lts-introduced flags to false",
            });
            return;
        }
        assertIfLocalForeignFieldNotAllowedInHybridSearchLookup(
            db,
            () => lookupIds(rf1),
            () => assert.eq(lookupIds(rf1), [1]),
        );
    });

    it("$lookup lf/ff with a multi-input $rankFusion applies the view's $match to every input", function () {
        if (isMultiversion) {
            jsTest.log.info("Skipping lf/ff case on multiversion fixture", {
                reason: "direct-to-shard explains default last-lts-introduced flags to false",
            });
            return;
        }
        assertIfLocalForeignFieldNotAllowedInHybridSearchLookup(
            db,
            () => lookupIds(rf2),
            () => assert.eq(lookupIds(rf2), [1]),
        );
    });

    it("$lookup subpipeline with a self-referencing $unionWith applies the view pipeline to both reads", function () {
        // The view's $skip must apply to the $lookup's foreign scan and to the $unionWith that
        // re-targets the same view. If the $unionWith bound the backing collection instead, _id 1
        // would appear in the results.
        const results = localColl
            .aggregate([
                {
                    $lookup: {
                        from: skipViewName,
                        pipeline: [{$unionWith: {coll: skipViewName}}],
                        as: "r",
                    },
                },
            ])
            .toArray();
        assert.eq(
            results[0].r.map((doc) => doc._id),
            [2, 2],
            tojson(results),
        );
    });
});

const rf1 = {$rankFusion: {input: {pipelines: {p1: [{$sort: {a: 1}}]}}}};
const rf2 = {
    $rankFusion: {input: {pipelines: {p1: [{$sort: {a: 1}}], p2: [{$sort: {a: -1}}]}}},
};
const lookupIds = (rankFusion) =>
    db[localColl.getName()]
        .aggregate([
            {
                $lookup: {
                    from: viewName,
                    localField: "k",
                    foreignField: "k",
                    as: "r",
                    pipeline: [rankFusion],
                },
            },
        ])
        .toArray()[0]
        .r.map((doc) => doc._id)
        .sort();
