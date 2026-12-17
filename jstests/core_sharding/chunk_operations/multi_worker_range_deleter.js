/**
 * Queues several range deletion tasks while range deletion is paused, then resumes it and checks
 * that all orphans are removed and no real document is deleted. Runs on a range sharded, a hashed
 * and a time series collection.
 *
 * @tags: [
 *   assumes_balancer_off,
 *   does_not_support_stepdowns,
 *   # This test performs explicit calls to shardCollection
 *   assumes_unsharded_collection,
 *   requires_2_or_more_shards,
 *   requires_timeseries,
 *   # rangeDeleterThreadsCount was introduced in 9.1
 *   requires_fcv_91,
 * ]
 */

import {runTimeseriesChunkCommand} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {findChunksUtil} from "jstests/sharding/libs/find_chunks_util.js";

describe("multi-worker range deleter", function () {
    const dbName = db.getName();
    const configDB = db.getSiblingDB("config");
    const shards = db.adminCommand({listShards: 1}).shards;
    const shardConns = Object.fromEntries(
        shards.map((shard) => [shard._id, new Mongo(shard.host, undefined, {gRPC: false})]),
    );

    const numRangeDeleterThreads = 4;
    const numChunksToMove = 2 * numRangeDeleterThreads;
    const numChunks = 2 * numChunksToMove;
    const docsPerChunk = 5;
    const numDocs = numChunks * docsPerChunk;
    const allKeys = Array.from({length: numDocs}, (_, k) => k);
    // Each chunk starts at one of these keys, so the document with that key sits on a chunk boundary.
    const boundaryKeys = Array.from({length: numChunks - 1}, (_, i) => (i + 1) * docsPerChunk);

    const rangeName = jsTestName() + "_range";
    const hashedName = jsTestName() + "_hashed";
    const timeseriesName = jsTestName() + "_timeseries";

    let donorId;
    let recipientId;
    let donorConn;
    let recipientConn;
    let movedChunks;
    let collections;

    function setOnAllShards(params) {
        for (const conn of Object.values(shardConns)) {
            assert.commandWorked(conn.adminCommand({setParameter: 1, ...params}));
        }
    }

    function waitForRangeDeletionsToDrain() {
        for (const conn of Object.values(shardConns)) {
            assert.soonRetryOnNetworkErrors(
                () =>
                    conn
                        .getDB("config")
                        .rangeDeletions.countDocuments({nss: {$regex: jsTestName()}}) === 0,
                "Timed out waiting for the range deletions of the test to drain",
            );
        }
    }

    function rawKeys(conn, collName, keyField) {
        return conn
            .getDB(dbName)
            .getCollection(collName)
            .find()
            .rawData()
            .toArray()
            .map((doc) => doc[keyField])
            .sort((a, b) => a - b);
    }

    function routedKeys(collName) {
        return db
            .getCollection(collName)
            .find()
            .toArray()
            .map((doc) => doc.k)
            .sort((a, b) => a - b);
    }

    // Returns the keys whose shard key value falls in one of the given chunks. Chunk bounds of a
    // hashed collection are hashed values, so the keys are compared in their hashed form.
    function keysInChunks(chunks, hashed) {
        return allKeys.filter((k) => {
            const value = hashed ? convertShardKeyToHashed(k) : k;
            return chunks.some((chunk) => {
                const field = Object.keys(chunk.min)[0];
                return (
                    bsonWoCompare({v: chunk.min[field]}, {v: value}) <= 0 &&
                    bsonWoCompare({v: value}, {v: chunk.max[field]}) < 0
                );
            });
        });
    }

    before(function () {
        // Pick a total of `numChunksToMove` at random to move to the recipient; the
        // rest stay on the donor.
        const seed =
            typeof TestData !== "undefined" && Number.isFinite(TestData.seed)
                ? TestData.seed
                : Date.now();
        Random.setRandomSeed(seed);
        jsTest.log.info("Picking the moved chunks", {seed});

        const candidateChunks = Array.from({length: numChunks}, (_, i) => i);
        movedChunks = [];
        while (movedChunks.length < numChunksToMove) {
            movedChunks.push(candidateChunks.splice(Random.randInt(candidateChunks.length), 1)[0]);
        }
        jsTest.log.info("Moved chunks", {movedChunks});

        assert.commandWorked(db.adminCommand({enableSharding: dbName}));
        donorId = db.getDatabasePrimaryShardId();
        recipientId = shards.map((shard) => shard._id).find((id) => id !== donorId);
        donorConn = shardConns[donorId];
        recipientConn = shardConns[recipientId];

        setOnAllShards({rangeDeleterThreadsCount: numRangeDeleterThreads});

        // Range-sharded collection.
        const rangeNs = dbName + "." + rangeName;
        assert.commandWorked(
            db.adminCommand({shardCollection: rangeNs, key: {k: 1}, numInitialChunks: 1}),
        );
        for (const boundary of boundaryKeys) {
            assert.commandWorked(db.adminCommand({split: rangeNs, middle: {k: boundary}}));
        }
        assert.commandWorked(
            db.getCollection(rangeName).insertMany(allKeys.map((k) => ({_id: k, k}))),
        );

        // Hashed-sharded collection.
        // A hashed collection is pre-split across shards even with numInitialChunks: 1, so move
        // every chunk to the donor and merge them before splitting at known boundaries.
        const hashedNs = dbName + "." + hashedName;
        assert.commandWorked(
            db.adminCommand({shardCollection: hashedNs, key: {k: "hashed"}, numInitialChunks: 1}),
        );
        for (const chunk of findChunksUtil.findChunksByNs(configDB, hashedNs).toArray()) {
            if (chunk.shard !== donorId) {
                assert.commandWorked(
                    db.adminCommand({
                        moveChunk: hashedNs,
                        bounds: [chunk.min, chunk.max],
                        to: donorId,
                    }),
                );
            }
        }
        if (findChunksUtil.countChunksForNs(configDB, hashedNs) > 1) {
            assert.commandWorked(
                db.adminCommand({mergeChunks: hashedNs, bounds: [{k: MinKey}, {k: MaxKey}]}),
            );
        }
        for (const boundary of boundaryKeys) {
            assert.commandWorked(
                db.adminCommand({split: hashedNs, middle: {k: convertShardKeyToHashed(boundary)}}),
            );
        }
        assert.commandWorked(
            db.getCollection(hashedName).insertMany(allKeys.map((k) => ({_id: k, k}))),
        );

        // Time-series collection.
        // Time-series chunk commands and raw bucket documents use the `meta` field.
        const timeseriesNs = dbName + "." + timeseriesName;
        assert.commandWorked(
            db.adminCommand({
                shardCollection: timeseriesNs,
                key: {k: 1},
                timeseries: {timeField: "t", metaField: "k"},
                numInitialChunks: 1,
            }),
        );
        for (const boundary of boundaryKeys) {
            runTimeseriesChunkCommand(db, {split: timeseriesNs, middle: {meta: boundary}});
        }
        assert.commandWorked(
            db.getCollection(timeseriesName).insertMany(allKeys.map((k) => ({t: new Date(), k}))),
        );

        collections = [
            {name: rangeName, ns: rangeNs, keyField: "k", isTimeseries: false, hashed: false},
            {name: hashedName, ns: hashedNs, keyField: "k", isTimeseries: false, hashed: true},
            {
                name: timeseriesName,
                ns: timeseriesNs,
                keyField: "meta",
                isTimeseries: true,
                hashed: false,
            },
        ];

        waitForRangeDeletionsToDrain();
    });

    after(function () {
        setOnAllShards({disableResumableRangeDeleter: false});
        for (const name of [rangeName, hashedName, timeseriesName]) {
            db.getCollection(name).drop();
        }
        setOnAllShards({rangeDeleterThreadsCount: 1});
    });

    it("deletes orphans without losing documents across range, hashed, and timeseries collections", function () {
        // Pause range deletion and move the selected chunks to queue up range deletion tasks.
        setOnAllShards({disableResumableRangeDeleter: true});
        for (const coll of collections) {
            const chunks = findChunksUtil
                .findChunksByNs(configDB, coll.ns)
                .sort({min: 1})
                .toArray();
            assert.eq(numChunks, chunks.length);
            coll.movedChunks = movedChunks.map((i) => chunks[i]);
            coll.movedKeys = keysInChunks(coll.movedChunks, coll.hashed);
            for (const i of movedChunks) {
                const cmd = {
                    moveChunk: coll.ns,
                    bounds: [chunks[i].min, chunks[i].max],
                    to: recipientId,
                };
                if (coll.isTimeseries) {
                    runTimeseriesChunkCommand(db, cmd);
                } else {
                    assert.commandWorked(db.adminCommand(cmd));
                }
            }
        }

        assert.eq(
            collections.length * movedChunks.length,
            donorConn.getDB("config").rangeDeletions.countDocuments({nss: {$regex: jsTestName()}}),
        );

        for (const coll of collections) {
            assert.eq(
                allKeys,
                rawKeys(donorConn, coll.name, coll.keyField),
                "documents deleted while paused",
            );
            assert.eq(
                coll.movedKeys,
                rawKeys(recipientConn, coll.name, coll.keyField),
                "wrong keys moved",
            );
            assert.eq(allKeys, routedKeys(coll.name));
        }

        // Resume range deletion and verify all orphans are removed without losing real documents.
        setOnAllShards({disableResumableRangeDeleter: false});
        waitForRangeDeletionsToDrain();

        for (const coll of collections) {
            const keptKeys = allKeys.filter((k) => !coll.movedKeys.includes(k));
            assert.eq(
                keptKeys,
                rawKeys(donorConn, coll.name, coll.keyField),
                "orphans left or real documents deleted",
            );
            assert.eq(coll.movedKeys, rawKeys(recipientConn, coll.name, coll.keyField));
            assert.eq(allKeys, routedKeys(coll.name));
        }
    });
});
