/**
 * Tests that $minMaxScaler min/max arguments are serialized consistently with other literals in
 * the $queryStats key, so queries differing only in those literals share one query shape.
 */
import {it} from "jstests/libs/mochalite.js";
import {getQueryStatsAggCmd, withQueryStatsEnabled} from "jstests/libs/query/query_stats_utils.js";

const collName = jsTestName();

function findMinMaxScalerSpecs(obj, out = []) {
    if (obj && typeof obj === "object") {
        for (const [k, v] of Object.entries(obj)) {
            if (k === "$minMaxScaler") {
                out.push(v);
            }
            findMinMaxScalerSpecs(v, out);
        }
    }
    return out;
}

it("should collapse $minMaxScaler queries differing only in min/max into one shape", function () {
    withQueryStatsEnabled(collName, (coll) => {
        const testDB = coll.getDB();
        assert.commandWorked(
            coll.insert([
                {_id: 1, x: 1},
                {_id: 2, x: 5},
                {_id: 3, x: 10},
            ]),
        );

        const run = (min, max) =>
            coll
                .aggregate([
                    {
                        $setWindowFields: {
                            sortBy: {_id: 1},
                            output: {scaled: {$minMaxScaler: {input: "$x", min: min, max: max}}},
                        },
                    },
                ])
                .toArray();
        run(4242, 9999);
        run(-555, 777);

        for (const transformIdentifiers of [false, true]) {
            // Filter on the presence of $minMaxScaler rather than the collection name, since the
            // collection name is transformed when 'transformIdentifiers' is set.
            const entries = getQueryStatsAggCmd(testDB.getSiblingDB("admin"), {
                transformIdentifiers,
            }).filter((e) => findMinMaxScalerSpecs(e.key.queryShape.pipeline).length > 0);
            assert.eq(1, entries.length, "expected a single query stats entry", {entries});
            const entry = entries[0];
            assert.eq(2, entry.metrics.execCount, "expected both runs in one entry", {entry});

            const specs = findMinMaxScalerSpecs(entry.key.queryShape.pipeline);
            assert.eq(1, specs.length, "expected one $minMaxScaler spec", {key: entry.key});
            assert.eq("?number", specs[0].min, "min should be shapified", {spec: specs[0]});
            assert.eq("?number", specs[0].max, "max should be shapified", {spec: specs[0]});
        }
    });
});
