/**
 * Verifies that mongos checks for interrupt while merging and serializing sharded distinct values.
 * Every shard returns the same large values array, so mongos performs four times as many merge
 * insertions as there are values in its final response. No failpoints, sleeps, or non-default
 * delinquency threshold are used.
 */

import {findMatchingLogLine} from "jstests/libs/log.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const numShards = 4;
const numDistinctValues = 10000;
const distinctComment = jsTestName() + "-COMMENT";

describe("sharded distinct router interrupt checking", function () {
    let st;
    let db;
    let coll;

    before(function () {
        st = new ShardingTest({
            shards: numShards,
            mongos: 1,
            config: 1,
            rs: {nodes: 1},
            mongosOptions: {
                setParameter: {
                    featureFlagRecordDelinquentMetrics: true,
                    overdueInterruptCheckSamplingRate: 1.0,
                },
            },
        });
        db = st.s.getDB(jsTestName());
        coll = db.coll;

        assert.commandWorked(st.s.adminCommand({enableSharding: db.getName()}));
        assert.commandWorked(
            st.s.adminCommand({movePrimary: db.getName(), to: st.shard0.shardName}),
        );
        assert.commandWorked(
            st.s.adminCommand({shardCollection: coll.getFullName(), key: {_id: 1}}),
        );

        for (let i = 1; i < numShards; ++i) {
            assert.commandWorked(st.splitAt(coll.getFullName(), {_id: i}));
            assert.commandWorked(
                st.s.adminCommand({
                    moveChunk: coll.getFullName(),
                    find: {_id: i},
                    to: st[`shard${i}`].shardName,
                }),
            );
        }

        const values = Array.from({length: numDistinctValues}, (_, i) => i);
        for (let i = 0; i < numShards; ++i) {
            assert.commandWorked(coll.insertOne({_id: i, a: values}));
        }

        for (let i = 0; i < numShards; ++i) {
            const shardColl = st[`shard${i}`].getDB(db.getName())[coll.getName()];
            assert.eq(shardColl.countDocuments({}), 1, {shard: st[`shard${i}`].shardName});
        }

        // Warm storage and allocator state so the measured command isolates router-side work.
        assert.commandWorked(db.runCommand({distinct: coll.getName(), key: "a"}));
        assert.commandWorked(db.adminCommand({profile: 0, slowms: -1}));
    });

    after(function () {
        if (st) {
            st.stop();
            st = null;
        }
    });

    it("checks during the mongos merge and final serialization", function () {
        const result = assert.commandWorked(
            db.runCommand({
                distinct: coll.getName(),
                key: "a",
                comment: distinctComment,
            }),
        );
        assert.eq(result.values.length, numDistinctValues, {numValues: result.values.length});

        const globalLog = assert.commandWorked(st.s.adminCommand({getLog: "global"}));
        const line = findMatchingLogLine(globalLog.log, {
            msg: "Slow query",
            type: "command",
            command: "distinct",
            comment: distinctComment,
        });
        assert.neq(line, null, "slow query log line for sharded distinct not found on mongos");
        const parsedLine = JSON.parse(line);
        jsTest.log.info("mongos distinct slow query log line", {parsedLine});
        assert.eq(parsedLine.attr.nreturned, numDistinctValues, {parsedLine});

        const delinquencyInfo = parsedLine.attr.delinquencyInfo;
        assert(
            !delinquencyInfo || !delinquencyInfo.overdueInterruptChecks,
            "sharded distinct was overdue on checking interrupts on mongos",
            {parsedLine},
        );
        assert.gte(
            parsedLine.attr.numInterruptChecks,
            numShards * numDistinctValues + numDistinctValues,
            "mongos merge and serialization did not each check for interrupt on every value",
            {parsedLine},
        );
    });
});
