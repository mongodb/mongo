/**
 * Checks that splitChunk, mergeChunks and mergeAllChunksOnShard fail with
 * ConflictingOperationInProgress while a create collection DDL coordinator still holds the critical
 * section (parked on the createCollectionHangBeforeExitCriticalSection failpoint). The create
 * coordinator commits the new collection with `allowChunkOperations: false` and only re-enables
 * chunk operations after releasing the critical section, so no chunk operation may commit in
 * between, and all of them must be accepted again once the critical section has been released.
 *
 * @tags: [
 *   featureFlagCreateRenameNewSetAllowChunkOperationsBehavior,
 * ]
 */
import {configureFailPoint, configureFailPointForRS} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {after, afterEach, before, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {findChunksUtil} from "jstests/sharding/libs/find_chunks_util.js";

// The merge operations need the collection to already have several chunks by the time the create
// coordinator holds the critical section. Zones defined before shardCollection make the create
// coordinator lay out the initial chunks along the zone boundaries. A single-shard cluster keeps
// every chunk on the same shard, so all of them are adjacent and mergeable.
const kZoneName = "zoneA";
const kZoneRanges = [
    {min: {x: 0}, max: {x: 10}},
    {min: {x: 10}, max: {x: 20}},
];
// The zone ranges above yield [MinKey, 0), [0, 10), [10, 20), [20, MaxKey).
const kInitialChunkBounds = [
    [MinKey, 0],
    [0, 10],
    [10, 20],
    [20, MaxKey],
];
const kNumInitialChunks = kInitialChunkBounds.length;

// How long the chunk operation is left running against the held critical section before concluding
// it is not making progress.
const kBlockedWindowMS = 3000;

describe("chunk operations serialize with the create collection critical section", function () {
    before(() => {
        this.st = new ShardingTest({shards: 1});
        // The flag defaults to on, but the fixture can start below its required FCV.
        if (
            !FeatureFlagUtil.isPresentAndEnabled(
                this.st.rs0.getPrimary().getDB("admin"),
                "CreateRenameNewSetAllowChunkOperationsBehavior",
            )
        ) {
            jsTest.log.info("Skipping: CreateRenameNewSetAllowChunkOperationsBehavior is disabled");
            this.st.stop();
            quit();
        }
        this.dbName = "serialize_with_create_db";

        // Let mergeAllChunksOnShard merge chunks no matter how recently they were created;
        // otherwise it returns early before reaching the check this test exercises.
        configureFailPointForRS(
            this.st.configRS.nodes,
            "overrideHistoryWindowInSecs",
            {seconds: -10},
            "alwaysOn",
        );
        configureFailPointForRS(
            this.st.rs0.nodes,
            "overrideHistoryWindowInSecs",
            {seconds: -10},
            "alwaysOn",
        );

        assert.commandWorked(
            this.st.s.adminCommand({
                enableSharding: this.dbName,
                primaryShard: this.st.shard0.shardName,
            }),
        );

        assert.commandWorked(
            this.st.s.adminCommand({addShardToZone: this.st.shard0.shardName, zone: kZoneName}),
        );

        this.removeZoneRanges = (ns) => {
            for (const range of kZoneRanges) {
                assert.commandWorked(
                    this.st.s.adminCommand({
                        updateZoneKeyRange: ns,
                        min: range.min,
                        max: range.max,
                        zone: null,
                    }),
                );
            }
        };

        this.countChunks = (ns) =>
            findChunksUtil.findChunksByNs(this.st.s.getDB("config"), ns).itcount();

        /**
         * Parks a `shardCollection` on `this.ns` right before it exits the critical section, runs
         * `chunkOpCmd` through mongos while the critical section is still held, and asserts that:
         *   - the chunk operation fails with ConflictingOperationInProgress without altering the
         *     chunk layout, and
         *   - chunk operations are accepted again once the critical section has been released.
         *
         * The chunk operation is run synchronously from this shell: it is expected to fail fast
         * rather than block, which is what makes the test deterministic (no sleeping involved).
         */
        this.assertRejectedByCreateCriticalSection = (chunkOpCmd, expectedNumChunksAfterwards) => {
            const hangCreate = configureFailPoint(
                this.st.rs0.getPrimary(),
                "createCollectionHangBeforeExitCriticalSection",
            );

            const createShell = startParallelShell(
                funWithArgs(function (ns) {
                    assert.commandWorked(db.adminCommand({shardCollection: ns, key: {x: 1}}));
                }, this.ns),
                this.st.s.port,
            );

            try {
                hangCreate.wait();

                assert.eq(kNumInitialChunks, this.countChunks(this.ns));

                // The zones have served their purpose. Drop them now that the chunks exist:
                // mergeAllChunksOnShard never merges across zone boundaries, and with one zone per
                // chunk it would have nothing to do. Zone ranges live on the config server, so this
                // is unaffected by the critical section held on the shard.
                this.removeZoneRanges(this.ns);

                assert.commandFailedWithCode(
                    this.st.s.adminCommand(chunkOpCmd),
                    ErrorCodes.ConflictingOperationInProgress,
                );

                assert.eq(
                    kNumInitialChunks,
                    this.countChunks(this.ns),
                    "chunk operation must not commit while the create critical section is held",
                );
            } finally {
                hangCreate.off();
                createShell();
            }

            // After create finishes, the chunk operation does work.
            assert.commandWorked(this.st.s.adminCommand(chunkOpCmd));
            assert.eq(expectedNumChunksAfterwards, this.countChunks(this.ns));
        };
    });

    after(() => {
        assert.commandWorked(
            this.st.s.adminCommand({
                removeShardFromZone: this.st.shard0.shardName,
                zone: kZoneName,
            }),
        );
        this.st.stop();
    });

    beforeEach(() => {
        // Fresh namespace per test: each test needs a create coordinator of its own.
        this.collName = "coll_" + new ObjectId().str;
        this.ns = this.dbName + "." + this.collName;

        // Pre-define the zones so that shardCollection lays out several initial chunks.
        for (const range of kZoneRanges) {
            assert.commandWorked(
                this.st.s.adminCommand({
                    updateZoneKeyRange: this.ns,
                    min: range.min,
                    max: range.max,
                    zone: kZoneName,
                }),
            );
        }
    });

    afterEach(() => {
        assert.commandWorkedOrFailedWithCode(
            this.st.s.getDB(this.dbName).runCommand({drop: this.collName}),
            ErrorCodes.NamespaceNotFound,
        );
    });

    it("rejects splitChunk while the create collection critical section is held", () => {
        this.assertRejectedByCreateCriticalSection(
            {split: this.ns, middle: {x: 5}},
            kNumInitialChunks + 1,
        );
    });

    it("rejects mergeChunks while the create collection critical section is held", () => {
        this.assertRejectedByCreateCriticalSection(
            {
                mergeChunks: this.ns,
                bounds: [{x: 0}, {x: 20}],
            },
            kNumInitialChunks - 1,
        );
    });

    it("rejects mergeAllChunksOnShard while the create collection critical section is held", () => {
        this.assertRejectedByCreateCriticalSection(
            {
                mergeAllChunksOnShard: this.ns,
                shard: this.st.shard0.shardName,
            },
            1,
        );
    });
});
