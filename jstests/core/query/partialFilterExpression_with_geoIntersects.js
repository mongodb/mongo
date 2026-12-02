/**
 * A $geoWithin query may use a partial index with a $geoIntersects filter only if the query region
 * is contained in the filter region.
 *
 * @tags: [
 *   uses_explain,
 *   # Explain will return a different plan when the collection becomes a time-series collection.
 *   exclude_from_timeseries_crud_passthrough,
 * ]
 */
import {getWinningPlanFromExplain, isCollscan, isIxscan} from "jstests/libs/query/analyze_plan.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const coll = db[jsTestName()];

const square = (lo, hi) => ({
    type: "Polygon",
    coordinates: [
        [
            [lo, lo],
            [hi, lo],
            [hi, hi],
            [lo, hi],
            [lo, lo],
        ],
    ],
});

function runQuery(region, path = "loc") {
    const query = coll.find({a: 1, [path]: {$geoWithin: {$geometry: region}}});
    return {
        plan: getWinningPlanFromExplain(query.explain("queryPlanner")),
        ids: query
            .toArray()
            .map((doc) => doc._id)
            .sort(),
    };
}

describe("$geoWithin query with a $geoIntersects partial index", function () {
    before(function () {
        coll.drop();
        assert.commandWorked(
            coll.insert([
                {_id: 0, a: 1, loc: {type: "Point", coordinates: [3, 3]}},
                {_id: 1, a: 1, loc: {type: "Point", coordinates: [7, 7]}},
                // Outside the index filter region, so not in the partial index.
                {
                    _id: 2,
                    a: 1,
                    loc: {type: "Point", coordinates: [12, 12]},
                    loc2: {type: "Point", coordinates: [3, 3]},
                },
            ]),
        );
        assert.commandWorked(
            coll.createIndex(
                {a: 1},
                {partialFilterExpression: {loc: {$geoIntersects: {$geometry: square(0, 10)}}}},
            ),
        );
    });

    after(function () {
        coll.drop();
    });

    it("uses the index when the query region is inside the filter region", function () {
        const {plan, ids} = runQuery(square(2, 4));
        assert(isIxscan(db, plan), "expected IXSCAN", {plan});
        assert.eq(ids, [0]);
    });

    it("does not use the index when the query region only overlaps the filter region", function () {
        const {plan, ids} = runQuery(square(5, 15));
        assert(isCollscan(db, plan), "expected COLLSCAN", {plan});
        assert.eq(ids, [1, 2]);
    });

    it("does not use the index when the query is on a different field than the filter", function () {
        const {plan, ids} = runQuery(square(2, 4), "loc2");
        assert(isCollscan(db, plan), "expected COLLSCAN", {plan});
        assert.eq(ids, [2]);
    });
});
