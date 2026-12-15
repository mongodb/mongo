/**
 * Tests that a collection with a clustered index can use and interpret a query hint.
 * @tags: [
 *   requires_fcv_52,
 *   # Non-_id cluster keys are only supported on unreplicated local collections (clustered_collection_hint.js covers _id).
 *   requires_local_collections,
 *   # Does not support sharding
 *   assumes_against_mongod_not_mongos,
 *   assumes_unsharded_collection,
 * ]
 */
import {testClusteredCollectionHint} from "jstests/libs/clustered_collections/clustered_collection_hint_common.js";

const conn = MongoRunner.runMongod({setParameter: {supportArbitraryClusterKeyIndex: true}});

const nonReplicatedDB = conn.getDB("local");
const collName = "coll";
const nonReplicatedColl = nonReplicatedDB[collName];

testClusteredCollectionHint(nonReplicatedColl, {ts: 1}, "ts_1");

MongoRunner.stopMongod(conn);
