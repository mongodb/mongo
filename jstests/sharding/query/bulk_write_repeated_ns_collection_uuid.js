/**
 * Tests that a sharded bulkWrite with multiple nsInfo entries for the same namespace but
 * different collectionUUIDs checks each op against the UUID of the entry it references, rather
 * than merging the entries and checking every op against the first entry's UUID.
 *
 * @tags: [
 *   requires_sharding,
 * ]
 */

import {describe, it, before, after} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {isUweEnabled} from "jstests/libs/query/uwe_utils.js";

describe("bulkWrite with repeated ns and different collectionUUIDs", function () {
    let st;
    let coll;
    let staleUUID;
    let currentUUID;

    const dbName = "test";
    const ns = `${dbName}.coll`;

    function getCollectionUUID() {
        const infos = coll.getDB().getCollectionInfos({name: coll.getName()});
        assert.eq(infos.length, 1, {infos});
        return infos[0].info.uuid;
    }

    function runBulkWrite(nsInfo, docs) {
        return st.s.adminCommand({
            bulkWrite: 1,
            ops: docs.map((doc, i) => ({insert: i, document: doc})),
            nsInfo,
            ordered: false,
        });
    }

    // Returns the reply item for op 'idx'.
    function replyItem(res, idx) {
        const item = res.cursor.firstBatch.find((item) => item.idx === idx);
        assert(item !== undefined, {res, idx});
        return item;
    }

    before(function () {
        st = new ShardingTest({mongos: 1, shards: 1});
        if (!isUweEnabled(st.s.getDB(dbName))) {
            st.stop();
            quit();
        }

        assert.commandWorked(
            st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
        );
        coll = st.s.getDB(dbName).getCollection("coll");
        recreateCollection();
        assert.commandWorked(coll.insert({existing: true}));
        currentUUID = getCollectionUUID();

        // Drop and recreate the collection so that 'currentUUID' becomes stale.
        assert(coll.drop());
        recreateCollection();
        staleUUID = currentUUID;
        currentUUID = getCollectionUUID();
        assert.neq(staleUUID, currentUUID);
    });

    // (Re)creates 'coll' as a sharded collection; dropping it first is left to the caller.
    function recreateCollection() {
        assert.commandWorked(st.s.getDB(dbName).createCollection(coll.getName()));
        assert.commandWorked(st.s.adminCommand({shardCollection: ns, key: {_id: 1}}));
    }

    after(function () {
        st.stop();
    });

    it("checks each op against the UUID of its own nsInfo entry", function () {
        const res = runBulkWrite(
            [
                {ns, collectionUUID: currentUUID},
                {ns, collectionUUID: staleUUID},
            ],
            [{_id: 1}, {_id: 2}],
        );
        assert.commandWorked(res);
        assert.eq(res.nErrors, 1, {res});
        assert.eq(replyItem(res, 0).ok, 1, {res});
        assert.eq(replyItem(res, 1).ok, 0, {res});
        assert.eq(replyItem(res, 1).code, ErrorCodes.CollectionUUIDMismatch, {res});
        assert.eq(coll.countDocuments({}), 1, "only the op with the current UUID should write");
        assert(coll.drop());
        recreateCollection();
        currentUUID = getCollectionUUID();
    });

    it("does not reject a correct UUID because of an earlier stale entry", function () {
        const res = runBulkWrite(
            [
                {ns, collectionUUID: staleUUID},
                {ns, collectionUUID: currentUUID},
            ],
            [{_id: 3}, {_id: 4}],
        );
        assert.commandWorked(res);
        assert.eq(res.nErrors, 1, {res});
        assert.eq(replyItem(res, 0).ok, 0, {res});
        assert.eq(replyItem(res, 0).code, ErrorCodes.CollectionUUIDMismatch, {res});
        assert.eq(replyItem(res, 1).ok, 1, {res});
        assert.eq(coll.countDocuments({}), 1, "only the op with the current UUID should write");
        assert(coll.drop());
        recreateCollection();
        currentUUID = getCollectionUUID();
    });

    it("does not drop a UUID when an earlier entry has none", function () {
        const res = runBulkWrite([{ns}, {ns, collectionUUID: staleUUID}], [{_id: 5}, {_id: 6}]);
        assert.commandWorked(res);
        assert.eq(res.nErrors, 1, {res});
        assert.eq(replyItem(res, 0).ok, 1, {res});
        assert.eq(replyItem(res, 1).ok, 0, {res});
        assert.eq(replyItem(res, 1).code, ErrorCodes.CollectionUUIDMismatch, {res});
        assert.eq(coll.countDocuments({}), 1, "only the op without a UUID should write");
    });
});
