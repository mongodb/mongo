/**
 * A find with no maxTimeMS can retry once the replica set monitor detects that its target is
 * unreachable, even if the original server has not returned a reply.
 *
 * @tags: [
 *   config_shard_incompatible,
 *   multiversion_incompatible,
 *   requires_mongobridge,
 *   temp_disabled_embedded_router_mongo_bridge,
 * ]
 */

import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {describe, it} from "jstests/libs/mochalite.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("find without maxTimeMS", function () {
    it("retries on the primary when the secondary becomes unreachable", function () {
        const st = new ShardingTest({
            shards: 1,
            rs: {nodes: 2},
            config: 1,
            mongosOptions: {setParameter: {heartBeatFrequencyMs: 1000}},
            useBridge: true,
        });

        try {
            const dbName = jsTestName();
            const collName = "coll";
            const doc = {_id: 1};
            const shard = st.rs0;
            assert.commandWorked(st.s.getDB(dbName).runCommand({
                insert: collName,
                documents: [doc],
                writeConcern: {w: "majority"},
            }));

            const secondary = shard.getSecondary();
            const pauseReply = configureFailPoint(secondary, "waitAfterCommandFinishesExecution", {
                ns: dbName + "." + collName,
                commands: ["find"],
            });
            const done = new CountDownLatch(1);
            const find = new Thread(function (host, dbName, collName, done) {
                try {
                    const conn = new Mongo(host);
                    return conn.getDB(dbName).runCommand({
                        find: collName,
                        filter: {_id: 1},
                        $readPreference: {mode: "secondaryPreferred"},
                    });
                } finally {
                    done.countDown();
                }
            }, st.s.host, dbName, collName, done);

            find.start();
            try {
                pauseReply.wait();
                secondary.discardMessagesFrom(st.s, 1.0);
                st.s.discardMessagesFrom(secondary, 1.0);

                assert.soon(
                    () => done.getCount() === 0,
                    "find must finish while the secondary is unreachable and its reply is paused",
                    45 * 1000,
                );
            } finally {
                secondary.discardMessagesFrom(st.s, 0.0);
                st.s.discardMessagesFrom(secondary, 0.0);
                pauseReply.off();
                find.join();
            }
            const result = assert.commandWorked(find.returnData());
            assert.eq([doc], result.cursor.firstBatch);
        } finally {
            st.stop();
        }
    });
});
