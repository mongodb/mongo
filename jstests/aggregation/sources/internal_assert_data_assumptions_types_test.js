/**
 * Tests for the $_internalAssertDataAssumptions stage's BSON type assertions.
 *
 * @tags: [
 *   # Older binaries do not support the types assertion.
 *   multiversion_incompatible,
 *   requires_fcv_90,
 *   requires_non_retryable_commands,
 * ]
 */

import {before, describe, it} from "jstests/libs/mochalite.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";

describe("$_internalAssertDataAssumptions type assertions", function () {
    const coll = db[jsTestName()];

    before(function () {
        coll.drop();
        assert.commandWorked(
            coll.insert([
                {_id: 1, a: 1, b: "string", c: {d: 10}},
                {_id: 2, a: 2, b: "another", c: {d: 20}},
                {_id: 3, a: 3, b: "text", c: {d: 30, e: [1, 2]}},
            ]),
        );
    });

    it("validates type unions and always allows missing fields", function () {
        runWithKnobs(
            db,
            () => {
                const result = coll
                    .aggregate([
                        {
                            $_internalAssertDataAssumptions: {
                                paths: ["a"],
                                types: [
                                    {path: "a", bsonTypes: ["double", "string"]},
                                    {path: "b", bsonTypes: ["string"]},
                                    {path: "c.d", bsonTypes: ["double"]},
                                    {path: "c.e", bsonTypes: ["array"]},
                                    {path: "missing", bsonTypes: []},
                                ],
                            },
                        },
                    ])
                    .toArray();
                assert.eq(result.length, 3);
            },
            {internalEnableDependencyGraphValidation: false},
        );
    });

    it("rejects wrong BSON types without coercion or array element matching", function () {
        runWithKnobs(
            db,
            () => {
                for (const [path, bsonTypes] of [
                    ["a", ["string"]],
                    ["a", ["long"]],
                    ["a", ["int"]],
                    ["b", ["int"]],
                    ["c.e", ["double"]],
                ]) {
                    const error = assert.throws(() =>
                        coll
                            .aggregate([
                                {$match: {_id: 3}},
                                {$_internalAssertDataAssumptions: {types: [{path, bsonTypes}]}},
                            ])
                            .toArray(),
                    );
                    assert.commandFailedWithCode(error, 14085001);
                    assert(error.message.includes(path), "Expected path in error", {error});
                    assert(
                        error.message.includes("getPathType"),
                        "Expected inferred type context in error",
                        {error},
                    );
                }
            },
            {internalEnableDependencyGraphValidation: false},
        );
    });

    it("preserves results with automatic type assertions through renames", function () {
        runWithKnobs(
            db,
            () => {
                const result = coll
                    .aggregate([
                        {$match: {a: {$type: "double", $not: {$type: "array"}}}},
                        {$project: {_id: 0, renamed: "$a", nested: "$c.d", absent: "$missing"}},
                        {$match: {renamed: {$gt: 0}}},
                    ])
                    .toArray();
                assert.sameMembers(result, [
                    {renamed: 1, nested: 10},
                    {renamed: 2, nested: 20},
                    {renamed: 3, nested: 30},
                ]);
            },
            {internalEnableDependencyGraphValidation: true},
        );
    });
});
