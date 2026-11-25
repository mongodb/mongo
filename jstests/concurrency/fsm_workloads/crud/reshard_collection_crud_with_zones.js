/**
 * Runs reshardCollection with forceRedistribution on the same shard key, with and without
 * explicit zones, alongside CRUD operations.
 *
 * After each reshard completes, verifies that the collection's config.tags still match the zones
 * and that chunk placement respects them.
 *
 * @tags: [
 *   requires_sharding,
 *   # The add/remove shard hook fails with ZoneStillInUse when it drains the only shard in a zone.
 *   assumes_stable_shard_list,
 * ]
 */

import {getUUIDFromConfigCollections} from "jstests/libs/uuid_util.js";

export const $config = (function () {
    const kZone0 = "reshard_collection_crud_with_zones_z0";
    const kZone1 = "reshard_collection_crud_with_zones_z1";

    // kZone0 owns two disjoint ranges so a single shard legitimately holds chunks from two zones.
    const kZones = [
        {zone: kZone0, min: {a: MinKey}, max: {a: 0}},
        {zone: kZone1, min: {a: 0}, max: {a: 5000}},
        {zone: kZone0, min: {a: 5000}, max: {a: MaxKey}},
    ];
    const kTotalWorkingDocuments = 8000;
    const kShardKey = {a: 1};
    const kMaxReshardExecutions = TestData.runningWithShardStepdowns ? 4 : 25;

    // Resharding drops the old collection once it commits, which kills the plans of the
    // operations still running against it.
    const kAcceptableCrudErrors = [ErrorCodes.QueryPlanKilled];

    function createDocuments(numDocs) {
        return Array.from({length: numDocs}, (_, i) => {
            const value = Random.randInt(kTotalWorkingDocuments);
            return {a: value, b: value, c: 0, d: i};
        });
    }

    function randomDocumentFilter() {
        return {a: Random.randInt(kTotalWorkingDocuments)};
    }

    function sortedByMin(docs) {
        return docs.slice().sort((x, y) => bsonWoCompare(x.min, y.min));
    }

    function containingZone(min, max) {
        return kZones.find(
            (zone) => bsonWoCompare(zone.min, min) <= 0 && bsonWoCompare(max, zone.max) <= 0,
        );
    }

    function assertTagsMatchZones(tags, ns) {
        const actual = sortedByMin(tags).map((t) => ({tag: t.tag, min: t.min, max: t.max}));
        const expected = sortedByMin(kZones).map((z) => ({tag: z.zone, min: z.min, max: z.max}));
        assert.docEq(expected, actual, `Unexpected config.tags for ${ns}`, {actual});
    }

    function assertChunksRespectZones(chunks, configDB, strictPlacement) {
        for (const chunk of chunks) {
            const zone = containingZone(chunk.min, chunk.max);
            assert.neq(undefined, zone, "Chunk range not covered by any zone", {chunk});
            if (!strictPlacement) {
                continue;
            }
            const shard = configDB.shards.findOne({_id: chunk.shard});
            assert.neq(undefined, shard, "Chunk owned by unknown shard", {chunk});
            assert(
                shard.tags && shard.tags.includes(zone.zone),
                "Chunk owned by a shard not tagged with its zone",
                {chunk, shard},
            );
        }
    }

    function verifyCommitted(configDB, sourceNs, strictPlacement) {
        assertTagsMatchZones(configDB.tags.find({ns: sourceNs}).toArray(), sourceNs);
        const chunks = configDB.chunks
            .find({uuid: getUUIDFromConfigCollections(configDB, sourceNs)})
            .toArray();
        assertChunksRespectZones(chunks, configDB, strictPlacement);
    }

    function executeReshard(db, collName, zones) {
        const cmd = {
            reshardCollection: `${db.getName()}.${collName}`,
            key: kShardKey,
            forceRedistribution: true,
            // TODO(SERVER-131275): Remove reshardingUUID once the reshardCollectionCoordinator supports retryability.
            reshardingUUID: UUID(),
        };
        if (zones) {
            cmd.zones = zones;
        }

        assert.commandWorked(db.adminCommand(cmd));
    }

    const states = {
        insert: function insert(db, collName) {
            const res = db.runCommand({insert: collName, documents: createDocuments(5)});
            assert.commandWorkedOrFailedWithCode(res, kAcceptableCrudErrors);
        },
        update: function update(db, collName) {
            const res = db.runCommand({
                update: collName,
                updates: [{q: randomDocumentFilter(), u: {$inc: {c: 1}}, multi: false}],
            });
            assert.commandWorkedOrFailedWithCode(res, kAcceptableCrudErrors);
        },
        delete: function (db, collName) {
            const res = db.runCommand({
                delete: collName,
                deletes: [{q: randomDocumentFilter(), limit: 1}],
            });
            assert.commandWorkedOrFailedWithCode(res, kAcceptableCrudErrors);
        },
        read: function read(db, collName) {
            const res = db.runCommand({
                find: collName,
                filter: randomDocumentFilter(),
                singleBatch: true,
                limit: 100,
            });
            assert.commandWorkedOrFailedWithCode(res, kAcceptableCrudErrors);
        },
        reshardCollection: function reshardCollection(db, collName) {
            if (this.tid !== 0 || this.reshardCount >= kMaxReshardExecutions) {
                return;
            }

            // Alternates between resharding with explicit zones input and resharding off the
            // collection's pre-existing zones.
            const zones = this.reshardCount % 2 === 0 ? kZones : undefined;
            executeReshard(db, collName, zones);
            this.reshardCount += 1;

            verifyCommitted(
                db.getSiblingDB("config"),
                `${db.getName()}.${collName}`,
                this.strictPlacement,
            );
        },
    };

    const nextStateProbabilities = {
        insert: 0.15,
        update: 0.15,
        delete: 0.15,
        read: 0.15,
        reshardCollection: 0.4,
    };

    const transitions = Object.fromEntries(
        Object.keys(nextStateProbabilities).map((state) => [
            state,
            Object.assign({}, nextStateProbabilities),
        ]),
    );

    function setup(db, collName) {
        const coll = db.getCollection(collName);
        assert.commandWorked(coll.insert(createDocuments(kTotalWorkingDocuments)));

        const admin = db.getSiblingDB("admin");
        const shards = db.getSiblingDB("config").shards.find().sort({_id: 1}).toArray();
        assert.commandWorked(admin.runCommand({addShardToZone: shards[0]._id, zone: kZone0}));
        assert.commandWorked(admin.runCommand({addShardToZone: shards[1]._id, zone: kZone1}));
        kZones.forEach(({zone, min, max}) => {
            assert.commandWorked(
                admin.runCommand({updateZoneKeyRange: coll.getFullName(), min, max, zone}),
            );
        });

        // Killing shards can interrupt chunk migrations, so only assert chunk ownership against
        // zone tags in suites that don't kill shards.
        this.strictPlacement = !TestData.killShards;
    }

    function teardown(db, collName) {
        const ns = db.getCollection(collName).getFullName();
        const admin = db.getSiblingDB("admin");

        kZones.forEach(({min, max}) => {
            assert.commandWorked(admin.runCommand({updateZoneKeyRange: ns, min, max, zone: null}));
        });
        db.getSiblingDB("config")
            .shards.find()
            .forEach((shard) => {
                [kZone0, kZone1].forEach((zone) => {
                    assert.commandWorked(admin.runCommand({removeShardFromZone: shard._id, zone}));
                });
            });
    }

    return {
        threadCount: 10,
        iterations: 25,
        startState: "reshardCollection",
        states: states,
        transitions: transitions,
        setup: setup,
        teardown: teardown,
        data: {reshardCount: 0, shardKey: kShardKey},
    };
})();
