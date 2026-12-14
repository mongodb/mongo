/**
 * A pre-image record whose '_id.ts' is a number rather than a Timestamp sorts below the minimum
 * valid RecordId for its nsUUID. A record with a non-date 'operationTime' must not influence
 * expiration either. The pre-image removal job must tolerate both records on restart.
 *
 * @tags: [
 *   requires_persistence,
 *   requires_replication,
 * ]
 */

import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const kNsUUID = UUID("3b241101-e2bb-4255-8caf-4136c566a120");
const kInvariantPattern = "Start position cannot be after end position";

describe("malformed pre-image records do not break truncate markers", function () {
    let rst;
    let primary;

    function waitForRemoverPasses(node, numPasses) {
        assert.soon(
            () => {
                const process = checkProgram(node.pid);
                assert(process.alive, "mongod exited during pre-image removal", {
                    pid: node.pid,
                    exitCode: process.exitCode,
                });

                // The counter is incremented on entry and exit, so one completed pass is two.
                const res = assert.commandWorked(
                    node.adminCommand({
                        configureFailPoint: "changeStreamPreImagesRemoverInvocationCounter",
                        mode: "alwaysOn",
                    }),
                );
                return res.count >= 2 * numPasses && res.count % 2 === 0;
            },
            () =>
                "timed out waiting for " + numPasses + " pre-image remover passes on " + node.host,
        );
    }

    before(function () {
        rst = new ReplSetTest({
            nodes: 1,
            nodeOptions: {
                setParameter: {
                    expiredChangeStreamPreImageRemovalJobSleepSecs: 1,
                    preImagesCollectionTruncateMarkersMinBytes: 1,
                },
            },
        });
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();

        // Build the in-memory markers before inserting the malformed record, matching a running
        // server that is cleanly restarted later.
        waitForRemoverPasses(primary, 1);
        clearRawMongoProgramOutput();
    });

    after(function () {
        rst?.stopSet();
    });

    it("does not stall on a record sorting past the nsUUID max bound", function () {
        const coll = primary.getDB("config").getCollection("system.preimages");
        const id = {
            nsUUID: UUID("3b241101-e2bb-4255-8caf-4136c566a121"),
            ts: Timestamp(4294967295, 4294967295),
            applyOpsIndex: NumberLong("9223372036854775807"),
            extra: NumberLong(1),
        };
        assert.commandWorked(coll.insert({_id: id, operationTime: new Date(0), preImage: {x: 1}}));

        clearRawMongoProgramOutput();
        const restarted = rst.restart(0);
        primary = rst.getPrimary();
        waitForRemoverPasses(primary, 2);

        assert(checkProgram(restarted.pid).alive, "mongod died during marker rebuild", {
            pid: restarted.pid,
            exitCode: checkProgram(restarted.pid).exitCode,
        });
        assert(!rawMongoProgramOutput(kInvariantPattern), "unexpected invariant failure", {
            logPattern: kInvariantPattern,
        });
    });

    it("stays alive after a clean restart", function () {
        assert.commandWorked(
            primary.getDB("config").runCommand({
                insert: "system.preimages",
                documents: [
                    {
                        // Numeric 'ts' decodes as Timestamp(0), which is expired relative to the oplog,
                        // but sorts below the valid RecordId range for 'kNsUUID'.
                        _id: {nsUUID: kNsUUID, ts: 1, applyOpsIndex: 0},
                        operationTime: new Date(0),
                        preImage: {x: 1},
                    },
                    {
                        // A Timestamp 'operationTime' must not be reinterpreted as a date.
                        _id: {nsUUID: kNsUUID, ts: Timestamp(2, 0), applyOpsIndex: 0},
                        operationTime: Timestamp(1, 1),
                        preImage: {x: 2},
                    },
                    {
                        _id: {nsUUID: kNsUUID, ts: Timestamp(3, 0), applyOpsIndex: 0},
                        operationTime: new Date(),
                        preImage: {x: 3},
                    },
                ],
            }),
        );

        const restarted = rst.restart(0);
        primary = rst.getPrimary();

        waitForRemoverPasses(primary, 2);

        assert(checkProgram(restarted.pid).alive, "mongod died after restart", {
            pid: restarted.pid,
        });
        assert.commandWorked(primary.adminCommand({ping: 1}));
        assert(!rawMongoProgramOutput(kInvariantPattern), "unexpected invariant failure", {
            logPattern: kInvariantPattern,
        });
    });

    it("rejects a numeric maxRecordId in truncateRange", function () {
        const res = primary.adminCommand({
            applyOps: [
                {
                    op: "c",
                    ns: "config.$cmd",
                    o: {
                        truncateRange: "config.system.preimages",
                        minRecordId: NumberLong(0),
                        maxRecordId: NumberLong(42),
                        bytesDeleted: 0,
                        docsDeleted: 0,
                    },
                },
            ],
        });
        assert.commandFailedWithCode(res, ErrorCodes.IllegalOperation);
        assert(checkProgram(primary.pid).alive, "mongod died during truncateRange", {
            pid: primary.pid,
            exitCode: checkProgram(primary.pid).exitCode,
        });
    });

    it("rejects a non-Timestamp ts in a truncateRange bound", function () {
        const coll = primary.getDB("config").getCollection("system.preimages");
        const badId = {nsUUID: kNsUUID, ts: MaxKey, applyOpsIndex: NumberLong(0)};
        assert.commandWorked(
            coll.insert({_id: badId, operationTime: new Date(), preImage: {x: 1}}),
        );

        const docs = coll.find({_id: badId}).showRecordId().toArray();
        assert.eq(1, docs.length);
        const res = primary.adminCommand({
            applyOps: [
                {
                    op: "c",
                    ns: "config.$cmd",
                    o: {
                        truncateRange: coll.getFullName(),
                        minRecordId: NumberLong(0),
                        maxRecordId: docs[0].$recordId,
                        bytesDeleted: 0,
                        docsDeleted: 0,
                    },
                },
            ],
        });
        assert.commandFailedWithCode(res, ErrorCodes.IllegalOperation);
        assert.eq(1, coll.countDocuments({_id: badId}), "malformed bound was truncated");
        assert(checkProgram(primary.pid).alive, "mongod died during truncateRange", {
            pid: primary.pid,
            exitCode: checkProgram(primary.pid).exitCode,
        });
    });

    it("rejects a numeric minRecordId in truncateRange", function () {
        const coll = primary.getDB("config").getCollection("system.preimages");
        const id = {
            nsUUID: kNsUUID,
            ts: Timestamp(1, 0),
            applyOpsIndex: NumberLong(0),
        };
        assert.commandWorked(coll.insert({_id: id, operationTime: new Date(), preImage: {x: 1}}));
        const maxRecordId = coll.find({_id: id}).showRecordId().toArray()[0].$recordId;

        const res = primary.adminCommand({
            applyOps: [
                {
                    op: "c",
                    ns: "config.$cmd",
                    o: {
                        truncateRange: coll.getFullName(),
                        minRecordId: NumberLong(0),
                        maxRecordId: maxRecordId,
                        bytesDeleted: 0,
                        docsDeleted: 0,
                    },
                },
            ],
        });
        assert.commandFailedWithCode(res, ErrorCodes.IllegalOperation);
        assert(checkProgram(primary.pid).alive, "mongod died during truncateRange", {
            pid: primary.pid,
            exitCode: checkProgram(primary.pid).exitCode,
        });
    });

    it("rejects garbage BinData as a truncateRange bound", function () {
        const coll = primary.getDB("config").getCollection("system.preimages");
        const id = {
            nsUUID: kNsUUID,
            ts: Timestamp(4, 0),
            applyOpsIndex: NumberLong(0),
        };
        assert.commandWorked(coll.insert({_id: id, operationTime: new Date(), preImage: {x: 1}}));
        const minRecordId = coll.find({_id: id}).showRecordId().toArray()[0].$recordId;

        const res = primary.adminCommand({
            applyOps: [
                {
                    op: "c",
                    ns: "config.$cmd",
                    o: {
                        truncateRange: coll.getFullName(),
                        minRecordId: minRecordId,
                        // Three NUL bytes: string format, but not a valid KeyString.
                        maxRecordId: BinData(0, "AAAA"),
                        bytesDeleted: 0,
                        docsDeleted: 0,
                    },
                },
            ],
        });
        assert.commandFailedWithCode(res, ErrorCodes.IllegalOperation);
        assert(checkProgram(primary.pid).alive, "mongod died during truncateRange", {
            pid: primary.pid,
            exitCode: checkProgram(primary.pid).exitCode,
        });
    });
});
