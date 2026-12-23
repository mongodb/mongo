/**
 * Tests the scoping behavior of globalThis state (e.g. variables stored on the global object)
 * across MozJS invocations in aggregation expressions.
 *
 * @tags: [
 *   requires_scripting,
 *   requires_fcv_90,
 * ]
 */
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const coll = db[jsTestName()];

before(() => {
    coll.drop();
    assert.commandWorked(
        coll.insertMany([
            {_id: 1, x: 1, text: "hello"},
            {_id: 2, x: 2, text: "world"},
            {_id: 3, x: 3, text: "mongo"},
        ]),
    );
});

after(() => {
    coll.drop();
});

describe("globalThis persists across MozJS commands within a query", () => {
    const mapFn = function () {
        if (!globalThis._savedEmit) {
            globalThis._savedEmit = emit;
        }
        emit(this.x, 1);
    };

    const reduceFn = function () {
        // Although this is a very contrived example, it simulates the case where a user stores
        // the emit function from one document's processing and accidentally calls it during the
        // processing of a later document, after the original emitState has been destroyed.
        if (globalThis._savedEmit) {
            globalThis._savedEmit(this.x, 999);
        }
        return 1;
    };

    it("stale emit call from $function throws an error", () => {
        const err = assert.throws(() => {
            coll.aggregate([
                {$sort: {_id: 1}},
                {$limit: 2},
                {
                    $project: {
                        emits: {
                            $_internalJsEmit: {
                                this: "$$ROOT",
                                eval: mapFn,
                            },
                        },
                        x: 1,
                    },
                },
                {
                    $addFields: {
                        _: {
                            $function: {
                                body: reduceFn,
                                args: [],
                                lang: "js",
                            },
                        },
                    },
                },
            ]).toArray();
        });
        assert.eq(err.code, 9712400, err);
    });

    it("cached emit called within $_internalJsEmit acts like a direct emit call", () => {
        // When _savedEmit is invoked from inside a $_internalJsEmit eval, emitData is still
        // live, so it routes to the current EmitState and produces a real KVP — identical to
        // calling emit() directly.
        const results = coll
            .aggregate([
                {$sort: {_id: 1}},
                {$limit: 2},
                {
                    $project: {
                        emits: {
                            $_internalJsEmit: {
                                this: "$$ROOT",
                                eval: mapFn,
                            },
                        },
                        x: 1,
                    },
                },
                {
                    $project: {
                        emits: {
                            $_internalJsEmit: {
                                this: "$$ROOT",
                                eval: function () {
                                    if (!globalThis._cachedEmit) {
                                        globalThis._cachedEmit = emit;
                                    }
                                    emit(this.x, 1);
                                    globalThis._cachedEmit(this.x, 999);
                                },
                            },
                        },
                        x: 1,
                    },
                },
            ])
            .toArray();

        for (let i = 0; i < results.length; i++) {
            const rEmits = results[i].emits;
            assert.eq(rEmits.length, 2, `Expected 2 emits: ${tojson(rEmits)}`);
            assert.eq(rEmits[0], {k: i + 1, v: 1}, results[0]);
            assert.eq(rEmits[1], {k: i + 1, v: 999}, results[0]);
        }
    });

    it("stale emit in mapreduce throws an error", () => {
        assert.commandFailedWithCode(
            db.runCommand({
                mapReduce: coll.getName(),
                map: mapFn,
                reduce: reduceFn,
                out: {inline: 1},
            }),
            9712400,
        );
    });

    it("A stored emit reference should not be available in subsequent queries", () => {
        coll.aggregate([
            {$sort: {_id: 1}},
            {$limit: 2},
            {
                $project: {
                    emits: {
                        $_internalJsEmit: {
                            this: "$$ROOT",
                            eval: mapFn,
                        },
                    },
                    x: 1,
                },
            },
        ]).toArray();

        const results = coll
            .aggregate([
                {$limit: 1},
                {
                    $addFields: {
                        found: {
                            $function: {
                                body: function () {
                                    return typeof globalThis._savedEmit;
                                },
                                args: [],
                                lang: "js",
                            },
                        },
                    },
                },
            ])
            .toArray();

        assert.eq(results[0].found, "undefined", results);
    });

    it("A $where cursor keeps its global state across getMores, and no other query sees it", () => {
        // A global named for this cursor only: a scope that another query ran in may keep its
        // globals (a pooled scope's reset() need not clear them), but none of them can be this one.
        const lastId = "_whereLastId_" + new ObjectId().str;
        // True only for a document right after the one evaluated last, so the cursor yields all
        // of them only if each getMore sees the global set while evaluating the previous one.
        const inOrder =
            `const expected = globalThis.${lastId} === undefined ? 1 : globalThis.${lastId} + 1;` +
            `globalThis.${lastId} = this._id;` +
            `return this._id === expected;`;
        const sawLastId = `return typeof globalThis.${lastId} !== 'undefined';`;

        // Through mongos, a shard may evaluate more documents than a batch holds, so only the
        // isolation holds there.
        const checkOrder = !FixtureHelpers.isMongos(db);
        // In _id order, which unlike the natural order is the same on every node (a secondary
        // stores the documents in the order it applies them), while still evaluating the documents
        // one batch at a time.
        const cursor = coll.find({$where: inOrder}).hint({_id: 1}).batchSize(1);
        const ids = [];
        while (cursor.hasNext()) {
            ids.push(cursor.next()._id);
            // Between the cursor's batches.
            assert.eq(0, coll.find({$where: sawLastId}).itcount(), {ids});
        }
        if (checkOrder) {
            assert.eq([1, 2, 3], ids);
        }
    });
});
