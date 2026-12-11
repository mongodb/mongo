/**
 * Join optimization can request sampled NDV from an empty collection.
 * @tags: [requires_sbe]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {joinOptUsed} from "jstests/libs/query/join_utils.js";

describe("join optimization with an empty NDV sample", function () {
    let conn;
    let db;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPathArrayness: true,
                internalEnableJoinOptimization: true,
            },
        });
        db = conn.getDB(jsTestName());
        assert.commandWorked(db.a.createIndex({a: 1}));
        assert.commandWorked(db.b.insertOne({}));
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    it("explains and executes a lookup into an empty indexed collection", function () {
        const pipeline = [
            {$lookup: {from: "a", localField: "_id", foreignField: "a", as: "test"}},
            {$unwind: "$test"},
        ];
        const explain = assert.commandWorked(db.b.explain().aggregate(pipeline));
        assert(joinOptUsed(explain), "expected join optimization", {explain});
        assert.eq(db.b.aggregate(pipeline).toArray(), []);
    });
});
