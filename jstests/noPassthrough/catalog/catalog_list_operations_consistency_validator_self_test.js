/**
 * Self-test for jstests/libs/catalog_list_operations_consistency_validator.js.
 *
 * @tags: [requires_profiling, requires_sharding]
 **/
import {assertCatalogListOperationsConsistencyForDb} from "jstests/libs/catalog_list_operations_consistency_validator.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("assertCatalogListOperationsConsistencyForDb on mongos", function () {
    let st;

    before(function () {
        st = new ShardingTest({shards: 2});
    });

    after(function () {
        st?.stop();
    });

    it("ignores shard-local system.profile entries outside the database primary", function () {
        const db = st.s.getDB(jsTestName());
        assert.commandWorked(
            st.s.adminCommand({enableSharding: db.getName(), primaryShard: st.shard0.shardName}),
        );
        assert.commandWorked(db.createCollection("coll"));

        // Create system.profile only on the non-primary shard so $listCatalog sees it while listCollections does not.
        const shard1Db = st.shard1.getDB(db.getName());
        assert.commandWorked(shard1Db.setProfilingLevel(2));
        assert.commandWorked(shard1Db.setProfilingLevel(0));

        const profilerNs = db.getName() + ".system.profile";
        const catalogEntries = st.s
            .getDB("admin")
            .aggregate([{$listCatalog: {}}, {$match: {ns: profilerNs}}])
            .toArray();
        assert.eq(
            [st.shard1.shardName],
            catalogEntries.map((entry) => entry.shard),
        );
        assert.eq(["coll"], db.getCollectionNames());

        assertCatalogListOperationsConsistencyForDb(db);
    });
});
