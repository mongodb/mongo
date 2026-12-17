/**
 * Compact streaming aggregation reuses group states without losing lookahead or owning outputs.
 * @tags: [requires_fcv_91]
 */
import {getNestedProperties, getQueryPlanners} from "jstests/libs/query/analyze_plan.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";

describe("Compact streaming aggregation", function () {
    let conn;
    let db;
    let coll;
    const index = {a: 1, b: 1, c: 1, d: 1};
    const accumulators = {
        total: {$sum: "$v"},
        n: {$sum: 1},
        count: {$count: {}},
        values: {$push: "$payload"},
    };

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagSbeStreamingGroup: true,
                featureFlagSbeCompactHashAgg: false,
                internalQueryFrameworkControl: "trySbeEngine",
                internalQueryExecYieldIterations: 1,
            },
        });
        assert.neq(null, conn, "mongod failed to start");
        db = conn.getDB(jsTestName());
        coll = db.coll;
    });

    beforeEach(function () {
        assert.commandWorked(db.createCollection(coll.getName()));
        assert.commandWorked(coll.createIndex(index));
    });

    afterEach(function () {
        coll.drop();
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    function runGroup(group, streamingEnabled, allowDiskUse, expectStreaming) {
        assert.commandWorked(
            db.adminCommand({setParameter: 1, featureFlagSbeStreamingGroup: streamingEnabled}),
        );
        coll.getPlanCache().clear();
        const pipeline = [{$sort: index}, {$group: group}];
        const options = {hint: index, allowDiskUse, cursor: {batchSize: 1}};
        const explain = coll.explain().aggregate(pipeline, options);
        const stages = getQueryPlanners(explain)
            .flatMap((planner) => getNestedProperties(planner, "slotBasedPlan"))
            .map((plan) => plan.stages)
            .join("\n");
        assert.eq(expectStreaming, stages.includes("streaming_group"), {stages, group});
        // Hash aggregation does not promise an output order, so compare results sorted by _id.
        return coll
            .aggregate(pipeline, options)
            .toArray()
            .sort((lhs, rhs) => bsonWoCompare({_id: lhs._id}, {_id: rhs._id}));
    }

    function compareWithHash(group, expectStreaming = true) {
        const reference = runGroup(group, false, false, false);
        for (const allowDiskUse of [false, true]) {
            const actual = runGroup(group, true, allowDiskUse, expectStreaming);
            assert.eq(reference.length, actual.length, {reference, actual});
            for (let i = 0; i < reference.length; ++i) {
                assert(bsonBinaryEqual(reference[i], actual[i]), {
                    reference: reference[i],
                    actual: actual[i],
                    allowDiskUse,
                });
            }
        }
    }

    it("reuses singleton states across clusters and getMore calls", function () {
        const docs = [];
        for (let a = 0; a < 16; ++a) {
            for (let row = 0; row < 32; ++row) {
                docs.push({a, v: row, payload: `cluster-${a}-row-${row}-owned-value`});
            }
        }
        assert.commandWorked(coll.insertMany(docs));
        compareWithHash({_id: "$a", ...accumulators});
    });

    it("preserves interleaved missing/null groups and the next cluster's lookahead", function () {
        const docs = [];
        for (let a = 0; a < 4; ++a) {
            for (let pass = 0; pass < 2; ++pass) {
                for (let mask = 0; mask < 8; ++mask) {
                    const doc = {a, v: mask + pass, payload: `owned-value-${a}-${pass}-${mask}`};
                    for (let bit = 0; bit < 3; ++bit) {
                        if ((mask >> bit) & 1) {
                            doc[["b", "c", "d"][bit]] = null;
                        }
                    }
                    docs.push(doc);
                }
            }
        }
        assert.commandWorked(coll.insertMany(docs));
        compareWithHash({_id: {a: "$a", b: "$b", c: "$c", d: "$d"}, ...accumulators});
    });

    it("resets widened numeric states before reusing them", function () {
        assert.commandWorked(
            coll.insertMany([
                {a: 0, v: NumberDecimal("1.25"), payload: "decimal-owned-value"},
                {a: 0, v: 0.5, payload: "double-owned-value"},
                {a: 1, v: NumberLong("2147483648"), payload: "long-owned-value"},
                {a: 2, v: 1, payload: "int-owned-value"},
                {a: 3, payload: "missing-owned-value"},
            ]),
        );
        compareWithHash({_id: "$a", ...accumulators});
    });

    it("takes the first value of each cluster, including a missing one", function () {
        const docs = [];
        for (let a = 0; a < 8; ++a) {
            for (let row = 0; row < 8; ++row) {
                const doc = {a, b: 0, c: 0, d: row, v: row};
                // Even clusters start without a payload, so their first value is null.
                if (a % 2 === 1 || row > 0) {
                    doc.payload = `cluster-${a}-row-${row}-owned-value`;
                }
                docs.push(doc);
            }
        }
        assert.commandWorked(coll.insertMany(docs));
        compareWithHash({
            _id: "$a",
            first: {$first: "$payload"},
            missing: {$first: "$nope"},
            total: {$sum: "$v"},
        });
    });

    it("takes the last value of each cluster, including a missing one", function () {
        const docs = [];
        for (let a = 0; a < 8; ++a) {
            for (let row = 0; row < 8; ++row) {
                const doc = {a, b: 0, c: 0, d: row, v: row};
                // Even clusters end without a payload, so their last value is null.
                if (a % 2 === 1 || row < 7) {
                    doc.payload = `cluster-${a}-row-${row}-owned-value`;
                }
                docs.push(doc);
            }
        }
        assert.commandWorked(coll.insertMany(docs));
        compareWithHash({
            _id: "$a",
            last: {$last: "$payload"},
            missing: {$last: "$nope"},
            total: {$sum: "$v"},
        });
    });

    it("takes the minimum and maximum of each cluster, skipping null and missing inputs", function () {
        assert.commandWorked(
            coll.insertMany([
                {a: 0, d: 0, payload: "large-owned-string-Z"},
                {a: 0, d: 1, payload: "large-owned-string-A"},
                {a: 0, d: 2, payload: null},
                {a: 0, d: 3},
                {a: 1, d: 0, payload: null},
                {a: 1, d: 1},
                {a: 2, d: 0, payload: 3},
                {a: 2, d: 1, payload: 1},
            ]),
        );
        compareWithHash({_id: "$a", min: {$min: "$payload"}, max: {$max: "$payload"}});
    });

    it("falls back for a mix of supported and unsupported accumulators", function () {
        assert.commandWorked(
            coll.insertMany([
                {a: 0, v: 2},
                {a: 0, v: 4},
                {a: 1, v: 8},
            ]),
        );
        compareWithHash({_id: "$a", total: {$sum: "$v"}, mean: {$avg: "$v"}}, false);
    });
});
