/**
 * Tests that values extracted from input documents for the $merge "on" fields are always compared
 * literally, and are never interpreted as query operators or regular expressions when $merge builds
 * the filter that selects the document to update in the target collection (SERVER-137006).
 *
 * This test creates unique indexes on a non-_id field, so it cannot be run in suites that
 * implicitly shard the collection with a hashed shard key.
 * @tags: [
 *   assumes_unsharded_collection,
 *   cannot_create_unique_index_when_using_hashed_shard_key,
 * ]
 */
import {after, beforeEach, describe, it} from "jstests/libs/mochalite.js";

const source = db.merge_on_fields_operator_injection_source;
const target = db.merge_on_fields_operator_injection_target;

// A pipeline-style 'whenMatched' always takes the update path, which is where the filter is built.
const replaceWithNew = [{$replaceWith: "$$new"}];

function seedTarget(docs) {
    target.drop();
    assert.commandWorked(target.createIndex({eid: 1}, {unique: true}));
    assert.commandWorked(target.insert(docs));
}

function runMerge(onValue, whenMatched) {
    source.drop();
    assert.commandWorked(source.insert({_id: 0, eid: onValue, s: "INCOMING"}));
    source.aggregate([
        {$project: {_id: 0, eid: 1, s: 1}},
        {
            $merge: {
                into: target.getName(),
                on: "eid",
                whenMatched,
                whenNotMatched: "insert",
            },
        },
    ]);
}

describe("$merge 'on' field values are matched literally", function () {
    after(function () {
        source.drop();
        target.drop();
    });

    beforeEach(function () {
        seedTarget([
            {eid: 1, s: "REAL-1"},
            {eid: 2, s: "REAL-2"},
            {eid: "str", s: "REAL-str"},
        ]);
    });

    // Before SERVER-137006 these were executed as a query predicate and silently overwrote an
    // unrelated document in the target collection.
    const executedAsPredicate = [{$eq: 1}, {$gte: MinKey}, {$in: [1, 2]}, {$ne: "nothing"}];

    // Before SERVER-137006 these were also parsed as a query predicate, but were not valid ones,
    // so they aborted the whole $merge with an error such as "unknown operator: $function". That
    // is the second symptom reported in SERVER-137006.
    const rejectedAsPredicate = [
        {$where: "true"},
        {$function: {body: "function() { return true; }", args: [], lang: "js"}},
        {$not: {}},
        {$nosuchoperator: 1},
    ];

    // Either way the value is data, not an instruction: it must compare literally.
    for (const onValue of [...executedAsPredicate, ...rejectedAsPredicate]) {
        it(`does not match an existing document for ${tojsononeline(onValue)}`, function () {
            runMerge(onValue, replaceWithNew);

            assert.eq(
                0,
                target.countDocuments({s: "INCOMING", eid: {$not: {$eq: onValue}}}),
                "an unrelated document was overwritten",
                {contents: target.find().toArray()},
            );
            assert.sameMembers(
                ["REAL-1", "REAL-2", "REAL-str"],
                target
                    .find({s: /^REAL-/}, {_id: 0, s: 1})
                    .toArray()
                    .map((d) => d.s),
                "pre-existing documents were modified",
            );
            // Having matched nothing, the operator-shaped value is inserted as a literal.
            assert.eq(
                1,
                target.countDocuments({eid: {$eq: onValue}}),
                "literal value was not inserted",
            );
        });
    }

    it("does not treat a regular expression as a pattern match", function () {
        runMerge(/^str$/, replaceWithNew);

        assert.eq(
            0,
            target.countDocuments({s: "INCOMING", eid: "str"}),
            "a string-keyed document was overwritten",
        );
        assert.eq(3, target.countDocuments({s: /^REAL-/}), "pre-existing documents were modified");
        assert.eq(4, target.countDocuments({}));
    });

    it("matches an existing document holding the same operator-shaped value", function () {
        seedTarget([
            {eid: 1, s: "REAL-1"},
            {eid: {$eq: 1}, s: "REAL-literal"},
        ]);

        runMerge({$eq: 1}, replaceWithNew);

        assert.eq(2, target.countDocuments({}));
        assert.eq(
            1,
            target.countDocuments({eid: 1, s: "REAL-1"}),
            "the scalar-keyed document was overwritten",
        );
        assert.eq(
            1,
            target.countDocuments({eid: {$eq: {$eq: 1}}, s: "INCOMING"}),
            "the literal match did not happen",
        );
    });

    it("matches literally on the insert-with-update-backup path as well", function () {
        // The 'replace' shorthand inserts first and only falls back to the update path on a
        // duplicate key error, so the target must already hold the literal value.
        seedTarget([
            {eid: 1, s: "REAL-1"},
            {eid: {$eq: 1}, s: "REAL-literal"},
        ]);

        runMerge({$eq: 1}, "replace");

        assert.eq(2, target.countDocuments({}));
        assert.eq(
            1,
            target.countDocuments({eid: 1, s: "REAL-1"}),
            "the scalar-keyed document was overwritten",
        );
        assert.eq(
            1,
            target.countDocuments({eid: {$eq: {$eq: 1}}, s: "INCOMING"}),
            "the literal match did not happen",
        );
    });

    it("still merges on ordinary scalar values", function () {
        runMerge(2, replaceWithNew);

        assert.eq(3, target.countDocuments({}));
        assert.eq(
            1,
            target.countDocuments({eid: 2, s: "INCOMING"}),
            "the scalar merge did not match",
        );
    });

    it("still merges on ordinary object values", function () {
        seedTarget([{eid: {foo: 1}, s: "REAL-obj"}]);

        runMerge({foo: 1}, replaceWithNew);

        assert.eq(1, target.countDocuments({}));
        assert.eq(
            1,
            target.countDocuments({eid: {$eq: {foo: 1}}, s: "INCOMING"}),
            "the object merge did not match",
        );
    });
});
