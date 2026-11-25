/**
 * Verify basic targeted mirrored reads behavior.
 *
 * @tags: [
 *   requires_replication,
 *   requires_fcv_82,
 *   grpc_incompatible,
 * ]
 */

import {MirrorReadsHelpers} from "jstests/libs/network/mirror_reads_helpers.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";

const kDbName = "targeted_mirror_reads_test";
const kCollName = "coll";

function verifyParameterOptions(
    parameterOptions,
    expectedStandardMirroringOptions,
    expectedTargetedMirroringOptions,
) {
    assert.hasFields(parameterOptions, ["samplingRate", "maxTimeMS", "targetedMirroring"]);

    assert.eq(parameterOptions.samplingRate, expectedStandardMirroringOptions.samplingRate);
    assert.eq(parameterOptions.maxTimeMS, expectedStandardMirroringOptions.maxTimeMS);

    assert.hasFields(parameterOptions.targetedMirroring, ["samplingRate", "maxTimeMS", "tag"]);
    assert.eq(
        parameterOptions.targetedMirroring.samplingRate,
        expectedTargetedMirroringOptions.samplingRate,
    );
    assert.eq(
        parameterOptions.targetedMirroring.maxTimeMS,
        expectedTargetedMirroringOptions.maxTimeMS,
    );
    assert.eq(parameterOptions.targetedMirroring.tag, expectedTargetedMirroringOptions.tag);
}

// Test that setting mirrorReads on a standalone is valid.
const conn = MongoRunner.runMongod();
assert.commandWorked(
    conn.getDB("admin").runCommand({
        setParameter: 1,
        mirrorReads: {
            "samplingRate": 0.05,
            "maxTimeMS": 5234,
            "targetedMirroring": {
                "samplingRate": 0.07,
                "maxTimeMS": 7234,
                "tag": {"hello": "world"},
            },
        },
    }),
);
MongoRunner.stopMongod(conn);

const rst = new ReplSetTest({
    nodes: 4,
    nodeOptions: {
        setParameter: {
            "failpoint.mirrorMaestroExpectsResponse": tojson({mode: "alwaysOn"}),
            "failpoint.mirrorMaestroTracksPending": tojson({mode: "alwaysOn"}),
            "mirrorReads": tojson({
                maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS,
                targetedMirroring: {
                    samplingRate: 1.0,
                    maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS,
                    tag: {"a": "1"},
                },
            }),
        },
    },
});
rst.startSet();
rst.initiate();

jsTestLog(`Attempting invalid targetedMirrorReads options`);
assert.commandFailed(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {targetedMirroring: 1},
    }),
);
assert.commandFailed(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {targetedMirroring: {samplingRate: ""}},
    }),
);
assert.commandFailed(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {targetedMirroring: {maxTimeMS: ""}},
    }),
);
assert.commandFailed(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {targetedMirroring: {tag: ""}},
    }),
);
assert.commandFailed(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {samplingRate: 1.0, targetedMirroring: {maxTimeMS: ""}},
    }),
);

jsTestLog(`Correctly set targetedMirrorReads options`);
let targetedOptions = {samplingRate: 0.5, maxTimeMS: 3000, tag: {"foo": "bar"}};
assert.commandWorked(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {targetedMirroring: targetedOptions},
    }),
);
let parameterOptions = rst.getPrimary().adminCommand({getParameter: 1, mirrorReads: 1}).mirrorReads;
verifyParameterOptions(
    parameterOptions,
    {samplingRate: 0.01, maxTimeMS: 1000} /* default options */,
    targetedOptions,
);

targetedOptions = {
    samplingRate: 1.0,
    maxTimeMS: 10000,
};
assert.commandWorked(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getPrimary(),
        value: {samplingRate: 0.5, targetedMirroring: targetedOptions},
    }),
);
parameterOptions = rst.getPrimary().adminCommand({getParameter: 1, mirrorReads: 1}).mirrorReads;
verifyParameterOptions(
    parameterOptions,
    {samplingRate: 0.5, maxTimeMS: 1000 /* default maxTimeMS */},
    {samplingRate: 1.0, maxTimeMS: 10000, tag: {} /* default tag */},
);

// Now check targeted mirroring behavior

// First, set the sampling rate to 0 so none of the initial reads are mirrored. This will make the
// assertions made later more predictable. We disable both the general and targeted sampling rates:
// processedAsSecondary is a single node-wide counter shared by both mirroring modes, so a stray
// general mirror would otherwise trip the targeted-mode assertions below.
rst.nodes.forEach(function (node) {
    assert.commandWorked(
        MirrorReadsHelpers.setParameter({
            nodeToReadFrom: node,
            value: MirrorReadsHelpers.kDisabledMirrorReadsParam,
        }),
    );
});

jsTestLog(`Doing a reconfig to set tags on secondaries`);
let tagOne = {"tag": "one"};
let tagTwo = {"tag": "two"};

let primary = rst.getPrimary();
let rsConfig = primary.getDB("local").system.replset.findOne();
rsConfig.members.forEach(function (member) {
    if (member.host != primary.host) {
        if (member._id % 2 == 0) {
            member.tags = tagOne;
        } else {
            member.tags = tagTwo;
        }
    }
});
rsConfig.version++;
assert.commandWorked(primary.adminCommand({replSetReconfig: rsConfig}));
rst.awaitSecondaryNodes();

// Assert the secondaries have the tag, but the primary does not.
rsConfig = primary.getDB("local").system.replset.findOne();
rsConfig.members.forEach(function (member) {
    if (member.host != primary.host) {
        if (member._id % 2 == 0) {
            member.tags = tagOne;
        } else {
            member.tags = tagTwo;
        }
    } else {
        assert.eq(member.tags, {});
    }
});

// Put in a datum
{
    let ret = rst
        .getPrimary()
        .getDB(kDbName)
        .runCommand({insert: kCollName, documents: [{x: 1}]});
    assert.commandWorked(ret);
}

{
    jsTestLog(`Testing targeted mirrored reads with tag: ` + tojson(tagOne));

    jsTestLog("Verifying mirrored reads for 'find' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {find: kCollName, filter: {}, maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagOne,
    );

    jsTestLog("Verifying mirrored reads for 'count' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {count: kCollName, query: {}, maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagOne,
    );

    jsTestLog("Verifying mirrored reads for 'distinct' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {distinct: kCollName, key: "x", maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagOne,
    );
}

{
    jsTestLog(`Now testing targeted mirrored reads with tag: ` + tojson(tagTwo));

    jsTestLog("Verifying mirrored reads for 'find' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {find: kCollName, filter: {}, maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagTwo,
    );

    jsTestLog("Verifying mirrored reads for 'count' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {count: kCollName, query: {}, maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagTwo,
    );

    jsTestLog("Verifying mirrored reads for 'distinct' commands");
    MirrorReadsHelpers.verifyMirrorReads(
        rst,
        MirrorReadsHelpers.kTargetedMode,
        kDbName,
        {distinct: kCollName, key: "x", maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        tagTwo,
    );
}

{
    jsTestLog(`Doing reconfig to change the set of nodes tagged with targetedMirroredReads tag`);
    let samplingRate = 1.0;
    let nodeToReadFrom = rst.getSecondaries()[0];
    let secondariesWithTag = MirrorReadsHelpers.getSecondariesWithTargetedTag(
        nodeToReadFrom,
        tagTwo,
    );
    // Execute setParameter before the reconfig so that we can be sure the reconfig is the thing
    // that triggers the hosts list to be updated.
    assert.commandWorked(
        MirrorReadsHelpers.setParameter({
            nodeToReadFrom: nodeToReadFrom,
            value: {
                samplingRate: 0.0,
                maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS,
                targetedMirroring: {
                    samplingRate: samplingRate,
                    maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS,
                    tag: tagTwo,
                },
            },
        }),
    );

    // Call this directly to ensure the setParameter isn't the trigger for updating the hosts, but
    // that the hosts are correctly updated after a reconfig
    jsTestLog("Verifying mirrored reads for 'find' commands");
    MirrorReadsHelpers.sendAndCheckReadsSucceedWithRate({
        rst: rst,
        nodeToReadFrom: rst.getSecondaries()[0],
        secondariesWithTag: secondariesWithTag,
        mirrorMode: MirrorReadsHelpers.kTargetedMode,
        db: kDbName,
        cmd: {find: kCollName, filter: {}, maxTimeMS: MirrorReadsHelpers.kLargeMaxTimeMS},
        minRate: samplingRate,
        maxRate: samplingRate,
        burstCount: MirrorReadsHelpers.kBurstCount,
    });
}

{
    jsTestLog(`Verify that the targeted sampling rate behaves independently from the general rate`);
    // MirrorMaestro caches a list of hosts for targeted reads but skips caching if the targeted
    // sampling rate is 0. To test host list caching without sending targeted reads, we use a
    // sampling rate > 0 and rely on this failpoint to ensure no targeted reads are sent.
    const fp = configureFailPoint(primary.getDB("admin"), "disableTargetedMirroring");

    let options = {
        "samplingRate": 1,
        "maxTimeMS": MirrorReadsHelpers.kLargeMaxTimeMS,
        "targetedMirroring": {
            "samplingRate": 0.5, // The value here doesn't matter as long as it's not zero.
            "maxTimeMS": MirrorReadsHelpers.kLargeMaxTimeMS,
            "tag": {"tag": "one"},
        },
    };
    assert.commandWorked(
        MirrorReadsHelpers.setParameter({nodeToReadFrom: primary, value: options}),
    );

    // Insert data to be read
    const db = primary.getDB(kDbName);
    let ret = db.runCommand({insert: kCollName, documents: [{x: 1}]});
    assert.commandWorked(ret);

    let before = MirrorReadsHelpers.getMirroredReadsStats(primary, kDbName);
    let initialStatsOnSecondaries = {};
    for (const secondary of rst.getSecondaries()) {
        initialStatsOnSecondaries[secondary.nodeId] = MirrorReadsHelpers.getMirroredReadsStats(
            secondary,
            kDbName,
        );
    }
    db.runCommand({find: kCollName, filter: {}});

    assert.soon(
        () =>
            MirrorReadsHelpers.getProcessedAsSecondaryTotal(
                rst,
                MirrorReadsHelpers.kGeneralMode,
                kDbName,
                initialStatsOnSecondaries,
                [],
            ) == 3,
        `Expected 3 general mirrored reads to be processed.`,
    );
    assert.eq(
        before.targetedSent,
        MirrorReadsHelpers.getMirroredReadsStats(primary, kDbName).targetedSent,
        `Expected 0 targeted mirrored reads to be sent.`,
    );

    fp.off();
}

// Reset param to avoid mirroring before next test case
assert.commandWorked(
    MirrorReadsHelpers.setParameter({
        nodeToReadFrom: rst.getSecondaries()[0],
        value: MirrorReadsHelpers.kDisabledMirrorReadsParam,
    }),
);

jsTestLog("Verifying erroredDuringSend field for 'find' commands failing to send");
MirrorReadsHelpers.verifyErroredDuringSend(
    rst,
    MirrorReadsHelpers.kTargetedMode,
    kDbName,
    kCollName,
    tagTwo,
);

rst.stopSet();
