/**
 * Tests the analyze command with the "fieldStats" and "compoundNdv" statTypes: parameter
 * validation and the shape of the field-stats documents it persists into system.stats.fieldStats.
 *
 * @tags: [
 *   featureFlagPersistentStats,
 * ]
 */
import {after, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {runWithKnobs} from "jstests/libs/query/knob_utils.js";
import {dropStatsColl} from "jstests/libs/query/persistent_samples_utils.js";
import {getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";
import {areViewlessTimeseriesEnabled} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";

const kFieldStatsCollName = "system.stats.fieldStats";
const kExpectedSchemaVersion = 1;
const kExpectedPrecision = 14;
const kDisableFieldDiscovery = {internalQueryAnalyzeMaxFieldPaths: 0};

function fieldStatsPaths(doc) {
    return doc._id.split("|").slice(2, -1);
}

describe("analyze field statistics", function () {
    before(function () {
        this.conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: true,
                internalQueryEnablePersistentNDVStats: true,
            },
        });
        this.db = this.conn.getDB("test");
        this.coll = this.db[jsTestName()];
        this.fieldStats = this.db[kFieldStatsCollName];

        this.analyze = (options, knobs) =>
            runWithKnobs(
                this.db,
                () => this.db.runCommand({analyze: this.coll.getName(), ...options}),
                knobs,
            );

        this.statsDocs = () => this.fieldStats.find().toArray();
    });

    after(function () {
        MongoRunner.stopMongod(this.conn);
    });

    beforeEach(function () {
        this.coll.drop();
        dropStatsColl(this.db, kFieldStatsCollName);
        // Three scalar/nullish values of "a" (7, 8 and missing); the object is excluded.
        // Two distinct values of "a.b" (1 and missing).
        assert.commandWorked(
            this.coll.insert([{a: 7}, {a: 7}, {a: 8}, {a: {b: 1}}, {other: true}]),
        );
    });

    it("collects indexed and discovered paths when no paths are supplied", function () {
        assert.commandWorked(this.coll.createIndex({b: 1}));
        assert.commandWorked(this.coll.createIndex({b: -1}));

        for (const options of [{}, {key: []}]) {
            assert.commandWorked(this.analyze({statType: "fieldStats", ...options}));
            assert.sameMembers(
                this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
                ["_id", "a", "a.b", "b", "other"],
            );
            dropStatsColl(this.db, kFieldStatsCollName);
        }
    });

    it("skips an index path that exceeds the field path depth limit", function () {
        const deepPath = Array(251).fill("a").join(".");
        assert.commandWorked(this.coll.createIndex({[deepPath]: 1, b: 1}, {name: "deepPath"}));

        assert.commandWorked(this.analyze({statType: "fieldStats"}, kDisableFieldDiscovery));
        assert.sameMembers(
            this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
            ["_id", "b"],
        );
    });

    it("counts indexed paths toward the server parameter limit", function () {
        const deepPath = Array(251).fill("a").join(".");
        assert.commandWorked(
            this.coll.createIndex({"a.0": 1, [deepPath]: 1, b: 1, c: 1}, {name: "compoundPaths"}),
        );

        for (const limit of [1, 2, 4]) {
            assert.commandWorked(
                this.analyze({statType: "fieldStats"}, {internalQueryAnalyzeMaxFieldPaths: limit}),
            );
            // Indexed paths remain required. Ineligible index paths do not consume the discovery budget.
            // At limit 4, the remaining budget allows discovery of the unindexed "a" field.
            assert.sameMembers(
                this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
                limit === 4 ? ["_id", "b", "c", "a"] : ["_id", "b", "c"],
            );
            dropStatsColl(this.db, kFieldStatsCollName);
        }
    });

    it("uses only eligible index paths", function () {
        assert.commandWorked(this.coll.createIndex({"a.b": 1}));
        assert.commandWorked(this.coll.createIndex({hashedOnly: "hashed"}));
        assert.commandWorked(this.coll.createIndex({a: 1, compoundOnly: 1}));
        assert.commandWorked(this.coll.createIndex({"a.0": 1, "a.b": -1, a: 1, compoundTail: 1}));
        assert.commandWorked(this.coll.createIndex({a: -1, hashedCompoundOnly: "hashed"}));
        assert.commandWorked(this.coll.createIndex({"$**": 1}));
        assert.commandWorked(this.coll.createIndex({"wildcardOnly.$**": 1, wildcardTail: 1}));
        assert.commandWorked(this.coll.createIndex({hiddenOnly: 1, hiddenTail: 1}, {hidden: true}));
        assert.commandWorked(this.coll.createIndex({"a.0": 1}));
        assert.commandWorked(this.coll.createIndex({other: 1, sparseTail: 1}, {sparse: true}));
        assert.commandWorked(
            this.coll.createIndex(
                {partialOnly: 1, partialTail: 1},
                {partialFilterExpression: {a: {$exists: true}}},
            ),
        );
        assert.commandWorked(this.coll.createIndex({planarOnly: "2d", planarTail: 1}));
        assert.commandWorked(this.coll.createIndex({textOnly: "text", textTail: 1}));

        assert.commandWorked(this.analyze({statType: "fieldStats"}, kDisableFieldDiscovery));
        assert.sameMembers(
            this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
            ["_id", "a", "a.b", "compoundOnly", "compoundTail", "hashedCompoundOnly", "hashedOnly"],
        );
    });

    it("uses indexes whose collation matches the collection", function () {
        this.coll.drop();
        assert.commandWorked(
            this.db.createCollection(this.coll.getName(), {collation: {locale: "en"}}),
        );
        assert.commandWorked(this.coll.createIndex({matching: 1}, {collation: {locale: "en"}}));
        assert.commandWorked(
            this.coll.createIndex(
                {matching: 1, matchingCompoundField: 1},
                {collation: {locale: "en"}},
            ),
        );
        assert.commandWorked(
            this.coll.createIndex(
                {matching: 1, mismatchedCompoundField: 1},
                {collation: {locale: "simple"}},
            ),
        );
        assert.commandWorked(this.coll.createIndex({simple: 1}, {collation: {locale: "simple"}}));
        assert.commandWorked(
            this.coll.createIndex({differentStrength: 1}, {collation: {locale: "en", strength: 2}}),
        );

        assert.commandWorked(this.analyze({statType: "fieldStats"}, kDisableFieldDiscovery));
        assert.sameMembers(
            this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
            ["_id", "matching", "matchingCompoundField"],
        );
    });

    it("collects paths from unique compound indexes", function () {
        assert.commandWorked(this.coll.deleteMany({}));
        assert.commandWorked(
            this.coll.insert([{uniqueField: 1, indexedDate: new Date()}, {uniqueField: 2}]),
        );
        assert.commandWorked(
            this.coll.createIndex({uniqueField: 1, indexedDate: 1}, {unique: true}),
        );

        assert.commandWorked(this.analyze({statType: "fieldStats"}, kDisableFieldDiscovery));
        assert.sameMembers(
            this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
            ["_id", "uniqueField", "indexedDate"],
        );
    });

    it("treats a collated clustered _id as an indexed path", function () {
        this.coll.drop();
        assert.commandWorked(
            this.db.createCollection(this.coll.getName(), {
                clusteredIndex: {key: {_id: 1}, unique: true},
                collation: {locale: "en"},
            }),
        );

        assert.commandWorked(this.analyze({statType: "fieldStats"}, kDisableFieldDiscovery));
        assert.sameMembers(
            this.statsDocs().map((doc) => fieldStatsPaths(doc)[0]),
            ["_id"],
        );
    });

    it("rejects sampleRate", function () {
        assert.commandFailedWithCode(
            this.analyze({statType: "fieldStats", key: "a", sampleRate: 0.5}),
            ErrorCodes.InvalidOptions,
        );
    });

    it("invalidates the histogram cache after a fieldStats write", function () {
        const refreshAndCheckHistogramEstimate = (expected) => {
            assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
            const plan = getWinningPlanFromExplain(this.coll.find({a: 7}).explain());
            assert.eq("Histogram", plan.estimatesMetadata?.ceSource, plan);
            assert.eq(expected, plan.cardinalityEstimate, plan);
        };
        runWithKnobs(
            this.db,
            () => {
                refreshAndCheckHistogramEstimate(2);
                assert.commandWorked(this.coll.updateOne({a: 8}, {$set: {a: 7}}));
                refreshAndCheckHistogramEstimate(3);
            },
            {internalQueryPlanRanker: "costBased", internalQueryCBRCEMode: "histogramCE"},
        );
    });

    it("rejects a sampleSize above the maximum", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a", sampleSize: 500000}));
        assert.commandFailedWithCode(
            this.analyze({statType: "fieldStats", key: "a", sampleSize: 500001}),
            ErrorCodes.BadValue,
        );
    });

    it("does not change the sketches with sampleSize or numberBuckets", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        const baseline = this.statsDocs()[0];
        for (const params of [{sampleSize: 2}, {numberBuckets: 10}]) {
            assert.commandWorked(
                this.analyze(Object.assign({statType: "fieldStats", key: "a"}, params)),
            );
            const doc = this.statsDocs()[0];
            assert.eq(doc.ndvSketch, baseline.ndvSketch);
            assert.eq(doc.mcvSketch, baseline.mcvSketch);
        }
    });

    it("limits the histogram buckets with numberBuckets", function () {
        const docs = [];
        for (let i = 0; i < 500; i++) {
            docs.push({a: i});
        }
        assert.commandWorked(this.coll.insert(docs));
        const bucketCount = (params) => {
            assert.commandWorked(
                this.analyze(Object.assign({statType: "fieldStats", key: "a"}, params)),
            );
            return this.statsDocs()[0].histogram.scalarHistogram.buckets.length;
        };
        assert.eq(bucketCount({numberBuckets: 5}), 5);
        assert.gt(bucketCount({}), 5);
    });

    it("rejects invalid key paths", function () {
        assert.commandFailedWithCode(this.analyze({statType: "fieldStats", key: ""}), 6799703);
        assert.commandFailedWithCode(this.analyze({statType: "fieldStats", key: "a.0.b"}), 6799704);
        assert.commandFailed(this.analyze({statType: "fieldStats", key: "$a"}));
    });

    it("rejects timeseries collections and views", function () {
        const tsColl = jsTestName() + "_ts";
        assert.commandWorked(this.db.createCollection(tsColl, {timeseries: {timeField: "t"}}));
        assert.commandFailedWithCode(
            this.db.runCommand({analyze: tsColl, statType: "fieldStats", key: "a"}),
            areViewlessTimeseriesEnabled(this.db)
                ? ErrorCodes.CommandNotSupported
                : ErrorCodes.CommandNotSupportedOnView,
        );
        this.db[tsColl].drop();

        const view = jsTestName() + "_view";
        assert.commandWorked(this.db.createView(view, this.coll.getName(), []));
        assert.commandFailedWithCode(
            this.db.runCommand({analyze: view, statType: "fieldStats", key: "a"}),
            ErrorCodes.CommandNotSupportedOnView,
        );
        this.db[view].drop();
    });

    it("works on capped collections", function () {
        const cappedName = jsTestName() + "_capped";
        assert.commandWorked(
            this.db.createCollection(cappedName, {capped: true, size: 1024 * 1024}),
        );
        assert.commandWorked(this.db[cappedName].insert([{a: 1}, {a: 2}]));
        assert.commandWorked(
            this.db.runCommand({analyze: cappedName, statType: "fieldStats", key: "a"}),
        );

        const docs = this.statsDocs();
        assert.eq(docs.length, 1, "expected a stats doc for the capped collection", {docs});
        assert.eq(docs[0].ndvSketch.ndv, NumberLong(2), "unexpected ndv", {docs});
        this.db[cappedName].drop();
    });

    it("rejects system collections", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        assert.commandFailedWithCode(
            this.db.runCommand({analyze: kFieldStatsCollName, statType: "fieldStats", key: "a"}),
            13175804,
        );
    });

    it("fails on a nonexistent collection", function () {
        assert.commandFailedWithCode(
            this.db.runCommand({analyze: "does_not_exist", statType: "fieldStats", key: "a"}),
            13175802,
        );
    });

    it("persists a field-stats document with the expected schema", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));

        const docs = this.statsDocs();
        assert.eq(docs.length, 1, "expected exactly one field-stats doc", {docs});
        const doc = docs[0];

        const uuid = extractUUIDFromObject(this.coll.getUUID());
        assert.eq(doc._id.split("|")[1], uuid, "unexpected UUID", {doc});
        assert.eq(fieldStatsPaths(doc), ["a"], "unexpected paths", {doc});

        assert.eq(doc.schemaVersion, kExpectedSchemaVersion, "unexpected doc", {doc});
        assert(doc.collectedAt instanceof Date, "collectedAt must be a date", {doc});
        assert.eq(doc.collation.locale, "simple", "unexpected default collation", {doc});
        const basic = doc.basicStatistics;
        assert.eq(basic.documentCount, NumberLong(5), "unexpected documentCount", {doc});
        assert.eq(basic.nonScalarCount, NumberLong(1), "unexpected nonScalarCount", {doc});
        assert.eq(basic.emptyArrayCount, NumberLong(0), "unexpected emptyArrayCount", {doc});
        assert.eq(basic.missingCount, NumberLong(1), "unexpected missingCount", {doc});
        assert.eq(basic.trueCount, NumberLong(0), "unexpected trueCount", {doc});
        assert.eq(basic.falseCount, NumberLong(0), "unexpected falseCount", {doc});
        assert.eq(basic.nanCount, NumberLong(0), "unexpected nanCount", {doc});
        // Scalars are the observed documents minus the missing and non-scalar ones: 7, 7 and 8.
        const typedDocs = basic.typeCount.reduce((sum, {count}) => sum + Number(count), 0);
        assert.eq(typedDocs, 3, "unexpected type counts", {doc});

        const sketch = doc.ndvSketch;
        // Distinct scalar/nullish values of "a": 7, 8 and missing.
        assert.eq(sketch.ndv, NumberLong(3), "unexpected ndv", {doc});
        assert.eq(sketch.precision, kExpectedPrecision, "unexpected precision", {doc});
        assert(sketch.registers instanceof BinData, "registers must be BinData", {doc});

        assert.sameMembers(doc.mcvSketch.entries, [
            {value: 7, estFreq: NumberLong(2), err: NumberLong(0)},
            {value: 8, estFreq: NumberLong(1), err: NumberLong(0)},
        ]);
    });

    it("applies a positive MCV counter limit", function () {
        // Repeat 8 so the retained entry passes heavy-hitter filtering.
        assert.commandWorked(this.coll.insert([{a: 8}, {a: 8}]));
        assert.commandWorked(
            this.analyze(
                {statType: "fieldStats", key: "a"},
                {internalQueryMaxMcvCountersPerField: 1},
            ),
        );
        assert.eq(
            this.statsDocs()[0].mcvSketch.entries.map((entry) => entry.value),
            [8],
        );
    });

    it("omits MCVs from statistics writes over 16 MiB", function () {
        assert.commandWorked(this.coll.deleteMany({}));
        const paths = Array.from({length: 24}, (_, i) => `field${i}`);
        // Each field has 1,000 distinct 900-byte values, repeated twice.
        const documents = Array.from({length: 2000}, (_, i) =>
            Object.fromEntries(paths.map((path) => [path, `${i % 1000}`.padEnd(900, "x")])),
        );
        assert.commandWorked(this.coll.insertMany(documents));

        // A single field fits and retains its MCVs, but all fields together exceed 16 MiB.
        assert.commandWorked(this.analyze({statType: "fieldStats", key: paths[0]}));
        const baseline = this.fieldStats.findOne();
        assert.eq(baseline.mcvSketch.entries.length, 1000);
        assert.gt(Object.bsonsize(baseline) * paths.length, 16 * 1024 * 1024);

        assert.commandWorked(this.analyze({statType: "fieldStats", key: paths}));
        const stats = this.statsDocs();
        assert.eq(stats.length, paths.length);
        for (const doc of stats) {
            assert.eq(doc.mcvSketch, undefined);
            assert.eq(doc.basicStatistics, baseline.basicStatistics);
            assert.eq(doc.ndvSketch, baseline.ndvSketch);
        }
    });

    it("replaces the document when rerun and keys dotted paths separately", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        const firstRun = this.statsDocs();
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        assert.eq(this.statsDocs().length, 1, "rerun must replace, not duplicate");

        // A new distinct value must be reflected after a rerun, along with a fresh collectedAt.
        assert.commandWorked(this.coll.insert({a: 9}));
        sleep(10);
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        assert.eq(this.statsDocs()[0].ndvSketch.ndv, NumberLong(4));
        assert.sameMembers(
            this.statsDocs()[0].mcvSketch.entries.map((entry) => entry.value),
            [7, 8, 9],
        );
        assert.gt(this.statsDocs()[0].collectedAt, firstRun[0].collectedAt);

        // A different key gets its own document. Distinct values of "a.b": 1 and missing.
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a.b"}));
        const docs = this.statsDocs();
        assert.eq(docs.length, 2, "expected one doc per field", {docs});
        const dottedDoc = docs.find((doc) => fieldStatsPaths(doc)[0] === "a.b");
        assert.eq(dottedDoc.ndvSketch.ndv, NumberLong(2), "unexpected ndv", {dottedDoc});
    });

    it("persists a compound document with n+2 sketches for a tuple key", function () {
        // Four extra documents make all four sketches produce pairwise different counts, so a
        // duplicated or misordered sketch in the persisted array cannot go unnoticed. Tuples of
        // (a, other): (7, missing) x2, (8, missing), (missing, true),
        // (null, missing), (missing, missing), (7, null) and (null, true).
        assert.commandWorked(
            this.coll.insert([{a: null}, {x: 1}, {a: 7, other: null}, {a: null, other: true}]),
        );

        // Deliberately unsorted: the command canonicalizes the order.
        assert.commandWorked(this.analyze({statType: "compoundNdv", key: ["other", "a"]}));

        const docs = this.statsDocs();
        assert.eq(docs.length, 1, "expected exactly one field-stats doc", {docs});
        const doc = docs[0];

        assert.eq(fieldStatsPaths(doc), ["a", "other"], "unexpected paths", {doc});
        assert.eq(doc.collation.locale, "simple", "unexpected default collation", {doc});

        assert.eq(doc.documentCount, NumberLong(9), "unexpected documentCount", {doc});

        // n+2 sketches for n = 2 fields, positionally keyed off the sorted paths: the strict
        // tuple sketch first, then the variant folding "a" (which merges two tuple pairs), then
        // the variant folding "other" (which merges one), then all-match (which merges three).
        const sketches = doc.ndvSketches;
        assert.eq(sketches.length, 4, "expected n+2 sketches", {doc});
        assert.eq(sketches[0].ndv, NumberLong(7), "unexpected strict ndv", {doc});
        assert.eq(sketches[1].ndv, NumberLong(5), "unexpected ndv folding 'a'", {doc});
        assert.eq(sketches[2].ndv, NumberLong(6), "unexpected ndv folding 'other'", {doc});
        assert.eq(sketches[3].ndv, NumberLong(4), "unexpected all-match ndv", {doc});
        for (const sketch of sketches) {
            assert.eq(sketch.precision, kExpectedPrecision, "unexpected precision", {doc});
            assert(sketch.registers instanceof BinData, "registers must be BinData", {doc});
        }
    });

    it("stores one compound document regardless of key order", function () {
        assert.commandWorked(this.analyze({statType: "compoundNdv", key: ["a", "other"]}));
        assert.commandWorked(this.analyze({statType: "compoundNdv", key: ["other", "a"]}));
        // The reversed order replaces the same document rather than creating a second one.
        assert.eq(this.statsDocs().length, 1, "expected a single doc per tuple");
    });

    it("persists one single-field document per path for an array key", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: ["other", "a"]}));
        const docs = this.statsDocs();
        assert.sameMembers(docs.map(fieldStatsPaths), [["a"], ["other"]]);
        for (const doc of docs) {
            assert(doc.ndvSketch, "expected a single-field NDV sketch", {doc});
            assert.eq(doc.ndvSketches, undefined, "unexpected compound sketches", {doc});
        }
    });

    it("requires at least two paths in an explicit compoundNdv key", function () {
        assert.commandFailedWithCode(this.analyze({statType: "compoundNdv", key: "a"}), 13176201);
        assert.commandFailedWithCode(this.analyze({statType: "compoundNdv", key: ["a"]}), 13176201);
    });

    it("rejects invalid compound keys", function () {
        assert.commandFailedWithCode(
            this.analyze({statType: "compoundNdv", key: ["a", "b", "c", "d"]}),
            13176201,
        );
        assert.commandFailedWithCode(
            this.analyze({statType: "compoundNdv", key: ["a", "a"]}),
            13176202,
        );
        // Overlapping paths describe redundant NDV components.
        assert.commandFailedWithCode(
            this.analyze({statType: "compoundNdv", key: ["a", "a.b"]}),
            13176203,
        );
        // Per-path validation applies to every tuple element.
        assert.commandFailedWithCode(
            this.analyze({statType: "compoundNdv", key: ["a", ""]}),
            6799703,
        );
    });

    it("rejects the array key form outside the field statistics statTypes", function () {
        assert.commandFailedWithCode(
            this.analyze({statType: "histograms", key: ["a", "other"]}),
            13176200,
        );
        assert.commandFailedWithCode(
            this.analyze({statType: "sample", key: ["a", "other"]}),
            13176200,
        );
    });

    it("keys stats by collection UUID across drop and recreate", function () {
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));

        this.coll.drop();
        assert.commandWorked(this.coll.insert({a: 1}));
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));

        // The recreated collection gets its own document; the old-UUID document stays behind
        // as an orphan (cleanup after collection drop is an accepted non-goal for now).
        const docs = this.statsDocs();
        assert.eq(docs.length, 2, "expected one doc per collection incarnation", {docs});
        const uuid = extractUUIDFromObject(this.coll.getUUID());
        const newDoc = docs.find((doc) => doc._id.split("|")[1] === uuid);
        assert.eq(newDoc.ndvSketch.ndv, NumberLong(1), "unexpected ndv", {docs});
    });

    const zero = NumberLong(0);
    for (const {name, statType, key} of [
        {name: "single-field", statType: "fieldStats", key: "a"},
        {name: "compound", statType: "compoundNdv", key: ["a", "other"]},
    ]) {
        it(`replaces ${name} statistics after an empty scan`, function () {
            assert.commandWorked(this.analyze({statType, key}));

            // Seed an old timestamp so refresh is observable without waiting for the clock.
            const previousCollectedAt = new Date(0);
            assert.commandWorked(
                this.fieldStats.updateOne({}, {$set: {collectedAt: previousCollectedAt}}),
            );
            assert.commandWorked(this.coll.deleteMany({}));
            assert.commandWorked(this.analyze({statType, key}));

            const docs = this.statsDocs();
            assert.eq(docs.length, 1, "rerun must replace the stats document", {docs});
            const doc = docs[0];
            assert.gt(doc.collectedAt, previousCollectedAt, "timestamp must be refreshed", {doc});

            if (statType === "fieldStats") {
                const basic = doc.basicStatistics;
                assert.eq(basic.documentCount, zero, "unexpected documentCount", {doc});
                assert.eq(basic.nonScalarCount, zero, "unexpected nonScalarCount", {doc});
                assert.eq(basic.missingCount, zero, "unexpected missingCount", {doc});
                assert.eq(basic.typeCount, [], "unexpected typeCount", {doc});
                assert.eq(doc.ndvSketch.ndv, zero, "unexpected NDV sketch", {doc});
                assert.eq(doc.mcvSketch.entries, [], "unexpected MCV sketch", {doc});
            } else {
                assert.eq(doc.documentCount, zero, "unexpected documentCount", {doc});
                assert.eq(
                    doc.ndvSketches.map(({ndv}) => ndv),
                    [zero, zero, zero, zero],
                    "unexpected NDV sketches",
                    {doc},
                );
            }
        });
    }

    it("excludes multikey documents from persisted NDV", function () {
        assert.commandWorked(this.coll.insert({a: [{b: 2}, {b: 3}]}));
        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a.b"}));
        assert.eq(this.fieldStats.findOne().ndvSketch.ndv, NumberLong(2));
    });

    it("uses the collection default collation for field stats and histogram keys", function () {
        this.coll.drop();
        assert.commandWorked(
            this.db.createCollection(this.coll.getName(), {collation: {locale: "en", strength: 2}}),
        );
        assert.commandWorked(
            this.coll.insert([
                {a: "ABC", b: "XYZ"},
                {a: "abc", b: "xyz"},
            ]),
        );

        assert.commandWorked(this.analyze({statType: "fieldStats", key: "a"}));
        const single = this.fieldStats.findOne();
        assert.eq(single.collation.locale, "en", "unexpected collation locale", {single});
        assert.eq(single.collation.strength, 2, "unexpected collation strength", {single});
        assert.eq(single.ndvSketch.ndv, NumberLong(1), "expected case-insensitive NDV", {single});
        assert.eq(
            single.mcvSketch.entries.map((entry) => entry.estFreq),
            [NumberLong(2)],
        );

        assert.commandWorked(this.analyze({statType: "histograms", key: "a"}));
        const updated = this.statsDocs();
        assert.eq(updated.length, 1, "expected the histogram to share the stats doc", {updated});
        assert.eq(updated[0]._id, single._id);
        assert(updated[0].histogram, "expected the histogram to be persisted", {updated});
        assert.eq(updated[0].ndvSketch, single.ndvSketch);
        assert.eq(updated[0].mcvSketch, single.mcvSketch);

        assert.commandWorked(this.analyze({statType: "compoundNdv", key: ["a", "b"]}));
        const compound = this.fieldStats.findOne({ndvSketches: {$exists: true}});
        assert.eq(compound.collation, single.collation);
        assert.eq(compound.ndvSketches[0].ndv, NumberLong(1), "expected case-insensitive NDV", {
            compound,
        });
    });

    it("rejects user $merge into the stats collection", function () {
        assert.commandFailedWithCode(
            this.db.runCommand({
                aggregate: this.coll.getName(),
                pipeline: [{$merge: {into: kFieldStatsCollName}}],
                cursor: {},
            }),
            31319,
        );
    });

    it("collects two- and three-field compound prefixes in index key order", function () {
        assert.commandWorked(this.coll.createIndex({z: 1, b: 1, c: -1, d: 1}));
        assert.commandWorked(this.coll.createIndex({c: 1, z: 1, b: 1}));

        assert.commandWorked(this.analyze({statType: "compoundNdv", key: []}));
        assert.sameMembers(this.statsDocs().map(fieldStatsPaths), [
            ["b", "z"],
            ["c", "z"],
            ["b", "c", "z"],
        ]);
    });

    it("keeps a valid compound prefix when the next index path overlaps", function () {
        assert.commandWorked(this.coll.createIndex({overlap: 1, peer: 1, "overlap.child": 1}));
        assert.commandWorked(this.analyze({statType: "compoundNdv"}));
        assert.sameMembers(this.statsDocs().map(fieldStatsPaths), [["overlap", "peer"]]);
    });

    it("uses compound indexes whose collation matches the collection", function () {
        this.coll.drop();
        assert.commandWorked(
            this.db.createCollection(this.coll.getName(), {collation: {locale: "en"}}),
        );
        assert.commandWorked(this.coll.createIndex({a: 1, b: 1}));
        assert.commandWorked(this.coll.createIndex({a: 1, c: 1}, {collation: {locale: "simple"}}));

        assert.commandWorked(this.analyze({statType: "compoundNdv"}));
        assert.sameMembers(this.statsDocs().map(fieldStatsPaths), [["a", "b"]]);
    });
});

describe("analyze statType: fieldStats gating", function () {
    it("fails without featureFlagPersistentStats", function () {
        // Explicitly disable to override all-feature-flags test variants.
        const conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: false,
                internalQueryEnablePersistentNDVStats: true,
            },
        });
        try {
            const db = conn.getDB("test");
            assert.commandWorked(db[jsTestName()].insert({a: 1}));
            assert.commandFailedWithCode(
                db.runCommand({analyze: jsTestName(), statType: "fieldStats", key: "a"}),
                ErrorCodes.CommandNotSupported,
            );
        } finally {
            MongoRunner.stopMongod(conn);
        }
    });

    it("fails without the internalQueryEnablePersistentNDVStats knob", function () {
        const conn = MongoRunner.runMongod({
            setParameter: {
                featureFlagPersistentStats: true,
                internalQueryEnablePersistentNDVStats: false,
            },
        });
        try {
            const db = conn.getDB("test");
            assert.commandWorked(db[jsTestName()].insert({a: 1}));
            assert.commandFailedWithCode(
                db.runCommand({analyze: jsTestName(), statType: "fieldStats", key: "a"}),
                ErrorCodes.CommandNotSupported,
            );
        } finally {
            MongoRunner.stopMongod(conn);
        }
    });

    // The fieldStats-statType-without-test-commands case lives in
    // analyze_field_stats_test_commands_disabled.js: it needs a mongod started without test
    // commands, which is incompatible with suites that inject failpoint setParameters.
});
