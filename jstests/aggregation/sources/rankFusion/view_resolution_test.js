/**
 * Tests that direct reads, $lookup, $unionWith, nested views, and $facet apply view
 * resolution correctly in conjunction with hybrid search.
 *
 * @tags: [
 *   requires_fcv_90,
 *   do_not_wrap_aggregations_in_facets,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {assertIfLocalForeignFieldNotAllowedInHybridSearchLookup} from "jstests/with_mongot/e2e_lib/search_e2e_utils.js";

const collName = jsTestName();
const isMultiversion = Boolean(TestData.multiversionBinVersion);

let originalPlanCacheDisabled;
before(function () {
    originalPlanCacheDisabled = assert.commandWorked(
        db.adminCommand({getParameter: 1, internalQueryDisablePlanCache: 1}),
    ).internalQueryDisablePlanCache;
    assert.commandWorked(db.adminCommand({setParameter: 1, internalQueryDisablePlanCache: true}));
});
after(function () {
    assert.commandWorked(
        db.adminCommand({
            setParameter: 1,
            internalQueryDisablePlanCache: originalPlanCacheDisabled,
        }),
    );
});

// TODO SERVER-121094 Remove this machinery when the flag is deleted.
function getHybridSearchExtensionsFlag() {
    return assert.commandWorked(
        db.adminCommand({getParameter: 1, featureFlagExtensionsInsideHybridSearch: 1}),
    ).featureFlagExtensionsInsideHybridSearch;
}
function setHybridSearchExtensionsFlag(value) {
    assert.commandWorked(
        db.adminCommand({setParameter: 1, featureFlagExtensionsInsideHybridSearch: value}),
    );
}

const viewColl = db.getCollection(collName + "_view_source");
const viewName = collName + "_filtered";
const skipViewName = collName + "_skip_view";
const localColl = db.getCollection(collName + "_lookup_local");

describe("$rankFusion on a view through a $lookup subpipeline", function () {
    before(function () {
        viewColl.drop();
        localColl.drop();
        assert.commandWorkedOrFailedWithCode(db.runCommand({drop: viewName}), [
            ErrorCodes.NamespaceNotFound,
        ]);
        assert.commandWorkedOrFailedWithCode(db.runCommand({drop: skipViewName}), [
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
    });

    after(function () {
        viewColl.drop();
        localColl.drop();
        assert.commandWorked(db.runCommand({drop: viewName}));
        assert.commandWorked(db.runCommand({drop: skipViewName}));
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

// A $lookup over view V1 whose definition $lookups view V2. V2 adds 1 to n, so a correct
// resolution reads n: 1.
const daBase = collName + "_da_base";
const daLocal = collName + "_da_local";
const daV1 = collName + "_da_V1";
const daV2 = collName + "_da_V2";

function setupDoubleApply() {
    db.getCollection(daBase).drop();
    db.getCollection(daLocal).drop();
    assert.commandWorkedOrFailedWithCode(db.runCommand({drop: daV1}), [
        ErrorCodes.NamespaceNotFound,
    ]);
    assert.commandWorkedOrFailedWithCode(db.runCommand({drop: daV2}), [
        ErrorCodes.NamespaceNotFound,
    ]);
    assert.commandWorked(db.getCollection(daBase).insert({_id: 1, n: 0}));
    assert.commandWorked(db.getCollection(daLocal).insert({_id: 1}));
    assert.commandWorked(db.createView(daV2, daBase, [{$set: {n: {$add: ["$n", 1]}}}]));
    assert.commandWorked(
        db.createView(daV1, daBase, [
            {$lookup: {from: daV2, as: "j", pipeline: [{$project: {n: 1}}]}},
        ]),
    );
}
function teardownDoubleApply() {
    db.getCollection(daBase).drop();
    db.getCollection(daLocal).drop();
    assert.commandWorked(db.runCommand({drop: daV1}));
    assert.commandWorked(db.runCommand({drop: daV2}));
}
const daViaLookup = (pipeline) =>
    db
        .getCollection(daLocal)
        .aggregate([
            {$lookup: {from: daV1, as: "r", pipeline: pipeline.concat([{$project: {j: 1}}])}},
        ])
        .toArray()[0].r[0].j[0].n;
function runDoubleApplyProbes() {
    return {
        direct: db[daV1].aggregate([]).toArray()[0].j[0].n,
        directRf: db[daV1].aggregate([rf2]).toArray()[0].j[0].n,
        plain: daViaLookup([{$sort: {_id: 1}}]),
        union: db
            .getCollection(daLocal)
            .aggregate([{$match: {_id: -1}}, {$unionWith: {coll: daV1, pipeline: [rf2]}}])
            .toArray()[0].j[0].n,
        lk1: daViaLookup([rf1]),
        lk2: daViaLookup([rf2]),
    };
}

describe("$lookup over a view whose definition $lookups another view (flag on)", function () {
    let originalFlag;
    before(function () {
        originalFlag = getHybridSearchExtensionsFlag();
        setHybridSearchExtensionsFlag(true);
        setupDoubleApply();
    });
    after(function () {
        teardownDoubleApply();
        setHybridSearchExtensionsFlag(originalFlag);
    });
    it("applies the inner view's stages exactly once on every path", function () {
        const probes = runDoubleApplyProbes();
        assert.eq(probes.direct, 1, "aggregate on V1", {probes});
        assert.eq(probes.directRf, 1, "aggregate on V1 with a 2-input $rankFusion", {probes});
        assert.eq(probes.plain, 1, "$lookup without $rankFusion", {probes});
        assert.eq(probes.union, 1, "$unionWith with a 2-input $rankFusion", {probes});
        assert.eq(probes.lk1, 1, "$lookup with a 1-input $rankFusion", {probes});
        assert.eq(probes.lk2, 1, "$lookup with a 2-input $rankFusion", {probes});
    });
});

describe("$lookup over a view whose definition $lookups another view (flag off)", function () {
    let originalFlag;
    before(function () {
        originalFlag = getHybridSearchExtensionsFlag();
        setHybridSearchExtensionsFlag(false);
        setupDoubleApply();
    });
    after(function () {
        teardownDoubleApply();
        setHybridSearchExtensionsFlag(originalFlag);
    });
    it("applies the inner view's stages exactly once on every path", function () {
        const probes = runDoubleApplyProbes();
        assert.eq(probes.direct, 1, "aggregate on V1", {probes});
        assert.eq(probes.directRf, 1, "aggregate on V1 with a 2-input $rankFusion", {probes});
        assert.eq(probes.plain, 1, "$lookup without $rankFusion", {probes});
        assert.eq(probes.union, 1, "$unionWith with a 2-input $rankFusion", {probes});
        assert.eq(probes.lk1, 1, "$lookup with a 1-input $rankFusion", {probes});
        assert.eq(probes.lk2, 1, "$lookup with a 2-input $rankFusion", {probes});
    });
});

describe("view-targeting $lookup and $unionWith inside a $rankFusion read their views", function () {
    const people = collName + "_inh_people";
    const citiesX = collName + "_inh_cities_x";
    const citiesY = collName + "_inh_cities_y";
    const citiesXView = collName + "_inh_cities_x_view";
    const citiesYView = collName + "_inh_cities_y_view";

    before(function () {
        for (const name of [people, citiesX, citiesY]) {
            db.getCollection(name).drop();
        }
        for (const view of [citiesXView, citiesYView]) {
            assert.commandWorkedOrFailedWithCode(db.runCommand({drop: view}), [
                ErrorCodes.NamespaceNotFound,
            ]);
        }
        assert.commandWorked(
            db.getCollection(people).insertMany([
                {_id: 0, city: "x"},
                {_id: 1, city: "y"},
            ]),
        );
        // cities_x holds a doc cities_x_view filters out (pop 99), so a read of the backing
        // collection is distinguishable from a read of the view (pop 10).
        assert.commandWorked(
            db.getCollection(citiesX).insertMany([
                {_id: 0, city: "x", pop: 10},
                {_id: 2, city: "zz", pop: 99},
            ]),
        );
        assert.commandWorked(db.getCollection(citiesY).insert({_id: 0, city: "y", pop: 20}));
        assert.commandWorked(db.createView(citiesXView, citiesX, [{$match: {city: "x"}}]));
        assert.commandWorked(db.createView(citiesYView, citiesY, [{$match: {city: "y"}}]));
    });

    after(function () {
        for (const name of [people, citiesX, citiesY]) {
            db.getCollection(name).drop();
        }
        for (const view of [citiesXView, citiesYView]) {
            assert.commandWorked(db.runCommand({drop: view}));
        }
    });

    it("reads the views, not their backing collections", function () {
        // $lookup over a view, nested in a $rankFusion pipeline; its subpipeline $unionWith's a
        // different view. The $lookup is uncorrelated, so the result is the same for every person.
        const res = db
            .getCollection(people)
            .aggregate([
                rf1,
                {
                    $lookup: {
                        from: citiesXView,
                        as: "cx",
                        pipeline: [
                            {
                                $unionWith: {
                                    coll: citiesYView,
                                    pipeline: [{$project: {pop: 1}}],
                                },
                            },
                            {$project: {pop: 1}},
                        ],
                    },
                },
            ])
            .toArray();

        // Every person got a lookup result: cities_x_view's doc first, then the $unionWith's
        // append of cities_y_view's doc. A backing-collection read of cities_x would surface
        // pop 99 here.
        assert.eq(res.length, 2, "every person doc produced a lookup result", {res});
        for (const doc of res) {
            assert.docEq(
                doc.cx.map((c) => c.pop),
                [10, 20],
                "lookup reads cities_x_view, unionWith appends cities_y_view",
                {res},
            );
        }
    });
});

describe("lf/ff $lookup over a view with a nested $unionWith does not leak the backing collection", function () {
    const people = collName + "_leak_people";
    const citiesX = collName + "_leak_cities_x";
    const citiesY = collName + "_leak_cities_y";
    const citiesXView = collName + "_leak_cities_x_view";
    const citiesYView = collName + "_leak_cities_y_view";

    before(function () {
        for (const name of [people, citiesX, citiesY]) {
            db.getCollection(name).drop();
        }
        for (const view of [citiesXView, citiesYView]) {
            assert.commandWorkedOrFailedWithCode(db.runCommand({drop: view}), [
                ErrorCodes.NamespaceNotFound,
            ]);
        }
        assert.commandWorked(
            db.getCollection(people).insertMany([
                {_id: 0, city: "x"},
                {_id: 1, city: "y"},
            ]),
        );
        // Each backing collection holds a doc its view filters out, so a read of the backing
        // collection (pop 99 / pop 88) is distinguishable from a read of the view (pop 10 / 20).
        assert.commandWorked(
            db.getCollection(citiesX).insertMany([
                {_id: 0, city: "x", pop: 10},
                {_id: 2, city: "y", pop: 99},
            ]),
        );
        assert.commandWorked(
            db.getCollection(citiesY).insertMany([
                {_id: 0, city: "y", pop: 20},
                {_id: 2, city: "x", pop: 88},
            ]),
        );
        assert.commandWorked(db.createView(citiesXView, citiesX, [{$match: {city: "x"}}]));
        assert.commandWorked(db.createView(citiesYView, citiesY, [{$match: {city: "y"}}]));
    });

    after(function () {
        for (const name of [people, citiesX, citiesY]) {
            db.getCollection(name).drop();
        }
        for (const view of [citiesXView, citiesYView]) {
            assert.commandWorked(db.runCommand({drop: view}));
        }
    });

    it("does not leak backing-collection docs", function () {
        // Ordinary lf/ff $lookup against a view, nested in a $rankFusion pipeline; its subpipeline
        // $unionWith's a different view.
        const res = db
            .getCollection(people)
            .aggregate([
                rf1,
                {
                    $lookup: {
                        from: citiesXView,
                        localField: "city",
                        foreignField: "city",
                        as: "cx",
                        pipeline: [
                            {
                                $unionWith: {
                                    coll: citiesYView,
                                    pipeline: [{$project: {pop: 1}}],
                                },
                            },
                            {$project: {pop: 1}},
                        ],
                    },
                },
            ])
            .toArray();

        const popsById = Object.fromEntries(res.map((d) => [d._id, d.cx.map((c) => c.pop)]));
        // The uncorrelated $unionWith appends cities_y_view's doc after the $lookup matches.
        assert.docEq(
            popsById[0],
            [10, 20],
            "lookup reads cities_x_view, unionWith reads cities_y_view",
            {res},
        );
        // cities_x_view has no city:"y" doc, so the backing-only pop 99 must not leak into the
        // match.
        assert.docEq(popsById[1], [20], "lookup does not read cities_x, the backing collection", {
            res,
        });
    });
});

// Three levels of nested views read through $lookup and $unionWith, with a $rankFusion pipeline in
// between. The chain is V3 -> V2 -> V1, where each view reaches the next through a $lookup on its
// backing collection.
const depthBase = collName + "_depth_base";
const depthLocal = collName + "_depth_local";
const depthV1 = collName + "_depth_V1";
const depthV2 = collName + "_depth_V2";
const depthV3 = collName + "_depth_V3";

function setupNestedDepth() {
    db.getCollection(depthBase).drop();
    db.getCollection(depthLocal).drop();
    for (const view of [depthV1, depthV2, depthV3]) {
        assert.commandWorkedOrFailedWithCode(db.runCommand({drop: view}), [
            ErrorCodes.NamespaceNotFound,
        ]);
    }
    assert.commandWorked(db.getCollection(depthBase).insert({_id: 1, n: 0}));
    assert.commandWorked(db.getCollection(depthLocal).insert({_id: 1}));
    // V1 is the non-idempotent leaf: a read through V1 adds 1 to n exactly once.
    assert.commandWorked(db.createView(depthV1, depthBase, [{$set: {n: {$add: ["$n", 1]}}}]));
    // V2 reaches V1 through a $lookup. The projection keeps the nested result reachable.
    assert.commandWorked(
        db.createView(depthV2, depthBase, [
            {$lookup: {from: depthV1, as: "a", pipeline: [{$project: {_id: 0, n: 1}}]}},
        ]),
    );
    // V3 reaches V2 through a $lookup, so one read through V3 crosses three levels of nesting.
    assert.commandWorked(
        db.createView(depthV3, depthBase, [
            {$lookup: {from: depthV2, as: "b", pipeline: [{$project: {_id: 0, a: 1}}]}},
        ]),
    );
}
function teardownNestedDepth() {
    db.getCollection(depthBase).drop();
    db.getCollection(depthLocal).drop();
    for (const view of [depthV1, depthV2, depthV3]) {
        assert.commandWorked(db.runCommand({drop: view}));
    }
}
function checkNestedDepth() {
    // Read the innermost n through a $lookup whose subpipeline runs $rankFusion.
    const viaLookup = db
        .getCollection(depthLocal)
        .aggregate([
            {$lookup: {from: depthV3, as: "r", pipeline: [rf1, {$project: {_id: 0, b: 1}}]}},
        ])
        .toArray();
    assert.eq(viaLookup[0].r[0].b[0].a[0].n, 1, "innermost view applied once through $lookup", {
        viaLookup,
    });

    // The same chain read through a $unionWith on V3.
    const viaUnion = db
        .getCollection(depthLocal)
        .aggregate([
            {$match: {_id: -1}},
            {$unionWith: {coll: depthV3, pipeline: [{$project: {_id: 0, b: 1}}]}},
        ])
        .toArray();
    assert.eq(viaUnion[0].b[0].a[0].n, 1, "innermost view applied once through $unionWith", {
        viaUnion,
    });
}

describe("three levels of nested views through $rankFusion (flag on)", function () {
    let originalFlag;
    before(function () {
        originalFlag = getHybridSearchExtensionsFlag();
        setHybridSearchExtensionsFlag(true);
        setupNestedDepth();
    });
    after(function () {
        teardownNestedDepth();
        setHybridSearchExtensionsFlag(originalFlag);
    });
    it("applies each view exactly once", function () {
        checkNestedDepth();
    });
});

describe("three levels of nested views through $rankFusion (flag off)", function () {
    let originalFlag;
    before(function () {
        originalFlag = getHybridSearchExtensionsFlag();
        setHybridSearchExtensionsFlag(false);
        setupNestedDepth();
    });
    after(function () {
        teardownNestedDepth();
        setHybridSearchExtensionsFlag(originalFlag);
    });
    it("applies each view exactly once", function () {
        checkNestedDepth();
    });
});

describe("$facet with view-targeting subpipelines (flag off)", function () {
    const src = collName + "_facet_src";
    const vSrc = collName + "_facet_v_src";
    const vOther = collName + "_facet_v_other";
    const vName = collName + "_facet_V";
    const vOtherName = collName + "_facet_VOther";

    let originalFlag;
    before(function () {
        originalFlag = getHybridSearchExtensionsFlag();
        setHybridSearchExtensionsFlag(false);

        for (const name of [src, vSrc, vOther]) {
            db.getCollection(name).drop();
        }
        for (const view of [vName, vOtherName]) {
            assert.commandWorkedOrFailedWithCode(db.runCommand({drop: view}), [
                ErrorCodes.NamespaceNotFound,
            ]);
        }
        assert.commandWorked(db.getCollection(src).insert({_id: 1}));
        assert.commandWorked(db.getCollection(vSrc).insert({_id: 1, n: 0}));
        assert.commandWorked(db.getCollection(vOther).insert({_id: 1, m: 0}));
        // Each view's $set increments a counter, so a double application reads as 2 instead of 1.
        assert.commandWorked(db.createView(vName, vSrc, [{$set: {n: {$add: ["$n", 1]}}}]));
        assert.commandWorked(db.createView(vOtherName, vOther, [{$set: {m: {$add: ["$m", 1]}}}]));
    });

    after(function () {
        for (const name of [src, vSrc, vOther]) {
            db.getCollection(name).drop();
        }
        for (const view of [vName, vOtherName]) {
            assert.commandWorked(db.runCommand({drop: view}));
        }
        setHybridSearchExtensionsFlag(originalFlag);
    });

    it("applies each view exactly once", function () {
        // $facet re-parses its subpipeline from raw BSON and bypasses the normal
        // bindResolvedNamespace pass, so each view is applied by the stage constructor's own
        // fallback.
        const res = db
            .getCollection(src)
            .aggregate([
                {
                    $facet: {
                        f1: [
                            {
                                $lookup: {
                                    from: vName,
                                    as: "j",
                                    pipeline: [{$project: {_id: 0, n: 1}}],
                                },
                            },
                            {$project: {j: 1}},
                        ],
                        f2: [
                            {$match: {_id: -1}},
                            {
                                $unionWith: {
                                    coll: vOtherName,
                                    pipeline: [{$project: {_id: 0, m: 1}}],
                                },
                            },
                        ],
                    },
                },
            ])
            .toArray();

        assert.eq(res[0].f1[0].j[0].n, 1, "facet $lookup view applied exactly once", {res});
        assert.eq(res[0].f2[0].m, 1, "facet $unionWith view applied exactly once", {res});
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
