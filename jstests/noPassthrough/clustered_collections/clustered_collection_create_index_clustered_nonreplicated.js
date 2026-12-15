/**
 * Tests createIndexes with the 'clustered' option on a replicated collection.
 *
 * @tags: [
 *   requires_fcv_53,
 *   # Tests createIndexes with the clustered option on the local database (clustered_collection_create_index_clustered.js covers replicated).
 *   requires_local_collections,
 *   # Does not support sharding
 *   assumes_against_mongod_not_mongos,
 *   assumes_unsharded_collection,
 * ]
 */
import {CreateIndexesClusteredTest} from "jstests/libs/clustered_collections/clustered_collection_create_index_clustered_common.js";

const conn = MongoRunner.runMongod();

const nonReplicatedDB = conn.getDB("local");
const collName = "coll";
const nonReplicatedColl = nonReplicatedDB[collName];

CreateIndexesClusteredTest.runBaseTests(nonReplicatedDB, collName);

MongoRunner.stopMongod(conn);
