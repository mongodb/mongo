/**
 * Property-based test that runs the validate command with fuzzed option combinations against a
 * small collection. The property passes as long as the server survives every combination, whether
 * validate succeeds or rejects the options, and fails if the server crashes.
 *
 * @tags: [
 *     requires_persistence,
 *     requires_replication,
 *     requires_wiredtiger,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {fc} from "jstests/third_party/fast_check/fc-4.6.0.js";

// TODO: use the shared constant once it exists on this branch.
const kPbtInterruptAfterTimeLimitMs = 2 * 60 * 1000;

const verifyConfigOverrideArb = fc.oneof(
    {
        weight: 90,
        arbitrary: fc.constantFrom(
            "",
            "dump_address",
            "dump_blocks",
            "dump_layout",
            "dump_pages",
            "dump_tree_shape",
        ),
    },
    {weight: 10, arbitrary: fc.string()},
);

const hexCharArb = fc.constantFrom(..."0123456789abcdefABCDEF");

const hashesArb = fc.array(fc.string({unit: hexCharArb, minLength: 1, maxLength: 8}), {
    maxLength: 4,
});

const timestampArb = fc.oneof(
    {
        weight: 90,
        arbitrary: fc.constantFrom(Timestamp(0, 0), Timestamp(1, 1), Timestamp(2 ** 31 - 1, 0)),
    },
    {
        weight: 10,
        arbitrary: fc
            .tuple(fc.integer({min: 0, max: 2 ** 31 - 1}), fc.integer({min: 0, max: 2 ** 31 - 1}))
            .map(([secs, inc]) => Timestamp(secs, inc)),
    },
);

const optionsArb = fc.record(
    {
        background: fc.boolean(),
        full: fc.boolean(),
        collHash: fc.boolean(),
        enforceFastCount: fc.boolean(),
        enforceFastSize: fc.boolean(),
        checkBSONConformance: fc.boolean(),
        repair: fc.boolean(),
        fixMultikey: fc.boolean(),
        metadata: fc.boolean(),
        logDiagnostics: fc.boolean(),
        hashPrefixes: hashesArb,
        revealHashedIds: hashesArb,
        atClusterTime: timestampArb,
        wiredtigerVerifyConfigurationOverride: verifyConfigOverrideArb,
    },
    {requiredKeys: []},
);

const docsArb = fc.array(
    fc.record({
        a: fc.integer({min: 0, max: 5}),
        b: fc.oneof(
            fc.constantFrom("x", "y", null),
            fc.array(fc.integer({min: 0, max: 3}), {maxLength: 3}),
        ),
    }),
    {minLength: 1, maxLength: 5},
);

const allowCrash = {allowedExitCode: MongoRunner.EXIT_ABORT};

function isUp(node) {
    try {
        return node.adminCommand({ping: 1}).ok === 1;
    } catch (e) {
        return false;
    }
}

function standaloneFixture() {
    let conn;
    return {
        start() {
            conn = MongoRunner.runMongod();
        },
        getPrimaryDb: () => conn.getDB("test"),
        getAllDbs: () => [conn.getDB("test")],
        awaitReplication() {},
        ensureUp() {
            if (!isUp(conn)) {
                const dbpath = conn.fullOptions.dbpath;
                MongoRunner.stopMongod(conn, undefined, allowCrash);
                conn = MongoRunner.runMongod({dbpath, noCleanData: true});
            }
        },
        stop() {
            MongoRunner.stopMongod(conn, undefined, isUp(conn) ? {} : allowCrash);
        },
    };
}

function replSetFixture() {
    let rst;
    return {
        start() {
            rst = new ReplSetTest({nodes: 3});
            rst.startSet();
            rst.initiate();
        },
        getPrimaryDb: () => rst.getPrimary().getDB("test"),
        getAllDbs: () => rst.nodes.map((node) => node.getDB("test")),
        awaitReplication: () => rst.awaitReplication(),
        ensureUp() {
            let restarted = false;
            rst.nodes.forEach((node, i) => {
                if (!isUp(node)) {
                    rst.stop(i, undefined, allowCrash);
                    rst.start(i, {}, true);
                    restarted = true;
                }
            });
            if (restarted) {
                rst.waitForPrimary();
                rst.awaitSecondaryNodes();
            }
        },
        stop() {
            const allUp = rst.nodes.every((node) => isUp(node));
            rst.stopSet(undefined, false, allUp ? {} : allowCrash);
        },
    };
}

const fcAssertArgs = {
    seed: 42,
    numRuns: 250,
    interruptAfterTimeLimit: kPbtInterruptAfterTimeLimitMs,
};

function runProperty(fixture) {
    const collName = jsTestName();
    fc.assert(
        fc
            .property(docsArb, fc.boolean(), optionsArb, (docs, withIndex, options) => {
                const coll = fixture.getPrimaryDb().getCollection(collName);
                assert.commandWorked(coll.insert(docs));
                if (withIndex) {
                    assert.commandWorked(coll.createIndex({a: 1, b: 1}));
                }
                fixture.awaitReplication();

                jsTest.log.info("Running validate", {docs, withIndex, options});
                for (const db of fixture.getAllDbs()) {
                    assert.commandWorked(db.adminCommand({fsync: 1}));
                    db.runCommand({validate: collName, ...options, maxTimeMS: 1000});
                    assert.commandWorked(db.adminCommand({ping: 1}));
                }
            })
            .beforeEach(() => {
                fixture.ensureUp();
                fixture.getPrimaryDb().getCollection(collName).drop();
            }),
        fcAssertArgs,
    );
}

describe("validate with fuzzed options", function () {
    for (const [name, makeFixture] of [
        ["a standalone", standaloneFixture],
        ["a replica set", replSetFixture],
    ]) {
        describe(`on ${name}`, function () {
            const fixture = makeFixture();
            before(() => fixture.start());
            after(() => fixture.stop());
            it("does not crash on any option combination", () => runProperty(fixture));
        });
    }
});
