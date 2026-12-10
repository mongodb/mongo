/**
 * Tests that when a donor's pre or post transition check fails before kBlockingWrites, the donor
 * trips a tripwire, releases the critical section, and the resharding operation aborts.
 *
 * @tags: [
 *   featureFlagReshardingPrePostConditionsValidations,
 *   uses_atclustertime,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {ReshardingTest} from "jstests/sharding/libs/resharding_test_fixture.js";

const kTripwireLogId = 4457000;

// DonorStateEnum integer values, as reshardingDonorCorruptContextBeforeValidation expects them.
const kDonorStates = {
    kDonatingInitialData: 2,
    kDonatingOplogEntries: 3,
};

describe("resharding donor transition validation failures", function () {
    let reshardingTest;
    let donorShardName;
    let recipientShardName;
    let donorRS;
    let caseNum = 0;
    const cleanups = [];

    function tripwireCount(conn) {
        return assert.commandWorked(conn.adminCommand({serverStatus: 1})).asserts.tripwire;
    }

    /**
     * Runs a resharding operation whose donor fails one transition check, configured by
     * 'corruptData', and asserts exactly one tripwire with 'tripwireCode' on the donor.
     */
    function runCase({corruptData, tripwireCode, expectedErrorCode = tripwireCode}) {
        const coll = reshardingTest.createShardedCollection({
            ns: `reshardingDb${caseNum++}.coll`,
            shardKeyPattern: {oldKey: 1},
            chunks: [{min: {oldKey: MinKey}, max: {oldKey: MaxKey}, shard: donorShardName}],
        });
        assert.commandWorked(
            coll.insert([
                {_id: 0, oldKey: -10, newKey: 10},
                {_id: 1, oldKey: 0, newKey: 0},
                {_id: 2, oldKey: 10, newKey: -10},
            ]),
        );

        const donorPrimary = donorRS.getPrimary();
        const tripwiresBefore = tripwireCount(donorPrimary);
        const corruptFp = configureFailPoint(
            donorPrimary,
            "reshardingDonorCorruptContextBeforeValidation",
            corruptData,
            {times: 1},
        );
        cleanups.push(() => corruptFp.off());

        reshardingTest.withReshardingInBackground(
            {
                newShardKeyPattern: {newKey: 1},
                newChunks: [
                    {min: {newKey: MinKey}, max: {newKey: MaxKey}, shard: recipientShardName},
                ],
            },
            () => {},
            {expectedErrorCode},
        );

        assert.eq(tripwiresBefore + 1, tripwireCount(donorPrimary));
        const tripwires = checkLog.getFilteredLogMessages(donorPrimary, kTripwireLogId, {
            error: (error) => error.code === tripwireCode,
        });
        assert.gte(tripwires.length, 1, "Missing tripwire log", {tripwireCode});

        // The donor released the critical section.
        assert.commandWorked(coll.insert({_id: 3, oldKey: 20, newKey: 20}));
    }

    before(function () {
        reshardingTest = new ReshardingTest({numDonors: 1, numRecipients: 1});
        reshardingTest.setup();

        donorShardName = reshardingTest.donorShardNames[0];
        recipientShardName = reshardingTest.recipientShardNames[0];
        donorRS = reshardingTest.getReplSetForShard(donorShardName);

        // Keep the coordinator in kApplying so a donor failure entering kDonatingOplogEntries
        // cannot race with the coordinator engaging the critical section (SERVER-141062).
        assert.commandWorked(
            reshardingTest._st.configRS
                .getPrimary()
                .adminCommand({setParameter: 1, reshardingRequireExplicitCommit: true}),
        );
    });

    afterEach(function () {
        while (cleanups.length) {
            cleanups.pop()();
        }
    });

    after(function () {
        // Tripwires make a node exit with EXIT_ABRUPT, so restart the tripped donor before
        // teardown. Step up another donor node first since elections are effectively disabled.
        const trippedDonor = donorRS.getPrimary();
        reshardingTest.stepUpNewPrimaryOnShard(donorShardName);
        donorRS.restart(trippedDonor, {allowedExitCode: MongoRunner.EXIT_ABRUPT});
        donorRS.awaitSecondaryNodes();
        donorRS.awaitReplication();

        reshardingTest.teardown();
    });

    // The coordinator aborts from kPreparingToDonate and kApplying respectively.
    for (const state of ["kDonatingInitialData", "kDonatingOplogEntries"]) {
        it(`aborts when the post check fails entering ${state}`, function () {
            runCase({
                corruptData: {post: true, state: kDonorStates[state]},
                tripwireCode: ErrorCodes.ReshardingPostconditionFailure,
            });
        });
    }

    it("aborts when the pre check fails entering kDonatingOplogEntries", function () {
        runCase({
            corruptData: {state: kDonorStates.kDonatingOplogEntries},
            tripwireCode: ErrorCodes.ReshardingPreconditionFailure,
        });
    });

    // TODO SERVER-141062: Add a case where the post check fails entering kPreparingToBlockWrites
    // (state 4 in reshardingDonorCorruptContextBeforeValidation) and assert the coordinator aborts
    // with ReshardingPostconditionFailure, without lowering reshardingCriticalSectionTimeoutMillis.
});
