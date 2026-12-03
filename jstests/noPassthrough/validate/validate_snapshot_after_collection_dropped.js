/**
 * Tests that 'validate' at a snapshot validates a collection that existed at that snapshot but is
 * no longer in the latest catalog: it was dropped, its database was dropped, it was renamed away,
 * a collection of the other type took its name, or it was re-created with other records and
 * indexes. The validation must report the snapshot's collection, not the latest one. Covers
 * foreground validation with 'atClusterTime' and background validation, which reads the last
 * checkpoint, on the primary and on a secondary.
 *
 * @tags: [
 *   requires_fsync,
 *   requires_persistence,
 *   requires_replication,
 * ]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {isDisagg} from "jstests/libs/oplog_truncation_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

describe("Validation at a snapshot of a collection that is gone from the latest catalog", function () {
    const collName = "coll";
    let dbCount = 0;

    function startReplSet(nodeOptions) {
        const rst = new ReplSetTest({
            nodes: [{}, {rsConfig: {priority: 0, votes: 0}}],
            nodeOptions,
        });
        rst.startSet();
        rst.initiate();
        rst.getSecondary().setSecondaryOk();
        return rst;
    }

    function createWithData(db, isTimeseries) {
        const options = isTimeseries ? {timeseries: {timeField: "t", metaField: "m"}} : {};
        assert.commandWorked(db.createCollection(collName, options));
        const docs = [];
        for (let i = 0; i < 20; i++) {
            docs.push({t: ISODate("2026-02-10T18:31:35.788Z"), m: i % 3, a: i});
        }
        assert.commandWorked(db[collName].insertMany(docs));
        assert.commandWorked(db[collName].createIndex({a: 1}));
    }

    function validateNow(db) {
        const res = assert.commandWorked(db.runCommand({validate: collName}));
        assert(res.valid, "live collection is not valid", {res});
        return {uuid: res.uuid, nrecords: res.nrecords, nIndexes: res.nIndexes};
    }

    function assertValidatedSnapshot(res, expected) {
        assert.commandWorked(res);
        assert(res.valid, "validation at the snapshot found the collection invalid", {res});
        assert.eq(res.errors.length, 0, "validation at the snapshot reported errors", {res});
        assert.eq(res.uuid, expected.uuid, "validated a different collection", {res});
        assert.eq(res.nrecords, expected.nrecords, "wrong record count", {res});
        assert.eq(res.nIndexes, expected.nIndexes, "wrong index count", {res});
    }

    function collectionType(isTimeseries) {
        return isTimeseries ? "timeseries" : "collection";
    }

    function assertLatestType(db, type) {
        const infos = db.getCollectionInfos({name: collName});
        const typeNow = infos.length ? infos[0].type : null;
        assert.eq(typeNow, type, "unexpected collection in the latest catalog", {infos});
    }

    function assertRecreatedWithOtherData(db, isTimeseries, expected) {
        assertLatestType(db, collectionType(isTimeseries));
        const live = validateNow(db);
        assert.neq(live.uuid, expected.uuid, "the collection was not re-created", {live});
        assert.neq(live.nrecords, expected.nrecords, "the record count did not change", {live});
        assert.neq(live.nIndexes, expected.nIndexes, "the index count did not change", {live});
    }

    describe("foreground validation with atClusterTime", function () {
        let rst;

        before(function () {
            rst = startReplSet({});
        });

        after(function () {
            rst.stopSet();
        });

        function setUp(isTimeseries) {
            const primary = rst.getPrimary();
            const db = primary.getDB(`${jsTestName()}_${++dbCount}`);
            createWithData(db, isTimeseries);
            const expected = validateNow(db);
            rst.awaitReplication();
            const atClusterTime = assert.commandWorked(primary.adminCommand({replSetGetStatus: 1}))
                .optimes.appliedOpTime.ts;
            return {db, expected, atClusterTime};
        }

        for (const isTimeseries of [false, true]) {
            const type = isTimeseries ? "timeseries" : "regular";

            it(`validates a ${type} collection after the collection was dropped`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert(db[collName].drop());
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the database was dropped`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert.commandWorked(db.dropDatabase());
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was renamed`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert.commandWorked(
                    db.adminCommand({
                        renameCollection: `${db.getName()}.${collName}`,
                        to: `${db.getName()}.${collName}_renamed`,
                    }),
                );
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was dropped, on a secondary`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert(db[collName].drop());
                rst.awaitReplication();
                const secondaryDb = rst.getSecondary().getDB(db.getName());
                assertLatestType(secondaryDb, null);
                const res = secondaryDb.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after a collection of the other type took its name`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert(db[collName].drop());
                createWithData(db, !isTimeseries);
                assertLatestType(db, collectionType(!isTimeseries));
                const res = db.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was re-created with other records and indexes`, function () {
                const {db, expected, atClusterTime} = setUp(isTimeseries);
                assert(db[collName].drop());
                createWithData(db, isTimeseries);
                // A new meta value, so a timeseries collection gets a new bucket.
                assert.commandWorked(
                    db[collName].insertOne({t: ISODate("2026-02-10T18:31:35.788Z"), m: 3, a: 20}),
                );
                assert.commandWorked(db[collName].createIndex({b: 1}));
                assertRecreatedWithOtherData(db, isTimeseries, expected);
                const res = db.runCommand({validate: collName, atClusterTime});
                assertValidatedSnapshot(res, expected);
            });
        }
    });

    describe("background validation", function () {
        let rst;
        let disagg;

        before(function () {
            // Stop the checkpoint thread, so the only checkpoints are the ones this test takes with
            // fsync before it removes the collection. Background validation reads the last
            // checkpoint.
            rst = startReplSet({syncdelay: 0});
            disagg = isDisagg(rst.getPrimary());
        });

        after(function () {
            rst.stopSet();
        });

        function setUp(isTimeseries, node = rst.getPrimary()) {
            const primary = rst.getPrimary();
            const db = primary.getDB(`${jsTestName()}_${++dbCount}`);
            createWithData(db, isTimeseries);
            const expected = validateNow(db);
            rst.awaitReplication();

            // On disaggregated storage only the primary checkpoints the shared tables, and a
            // secondary picks up the checkpoints the primary publishes asynchronously. Otherwise
            // each node checkpoints itself. fsync checkpoints at the node's stable timestamp, which
            // can lag its last applied write. Retry until a background validation sees the data and
            // indexes. 'nrecords' and 'nIndexes' are int32 in the reply, so they compare as
            // numbers. 'state' is logged as the attr of a failed assert.soon.
            // TODO (SERVER-140581): Revisit fsync use in disagg.
            const checkpointNode = disagg ? primary : node;
            const state = {expected, last: null};
            assert.soon(
                () => {
                    assert.commandWorked(checkpointNode.adminCommand({fsync: 1}));
                    const res = node
                        .getDB(db.getName())
                        .runCommand({validate: collName, background: true});
                    state.last = res;
                    return (
                        res.ok === 1 &&
                        res.nrecords === expected.nrecords &&
                        res.nIndexes === expected.nIndexes
                    );
                },
                "checkpoint does not hold the collection with its data and indexes",
                undefined,
                undefined,
                {},
                state,
            );
            return {db, expected};
        }

        for (const isTimeseries of [false, true]) {
            const type = isTimeseries ? "timeseries" : "regular";

            it(`validates a ${type} collection after the collection was dropped`, function () {
                const {db, expected} = setUp(isTimeseries);
                assert(db[collName].drop());
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the database was dropped`, function () {
                const {db, expected} = setUp(isTimeseries);
                assert.commandWorked(db.dropDatabase());
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was renamed`, function () {
                const {db, expected} = setUp(isTimeseries);
                assert.commandWorked(
                    db.adminCommand({
                        renameCollection: `${db.getName()}.${collName}`,
                        to: `${db.getName()}.${collName}_renamed`,
                    }),
                );
                assertLatestType(db, null);
                const res = db.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was dropped, on a secondary`, function () {
                const secondary = rst.getSecondary();
                const {db, expected} = setUp(isTimeseries, secondary);
                assert(db[collName].drop());
                rst.awaitReplication();
                const secondaryDb = secondary.getDB(db.getName());
                assertLatestType(secondaryDb, null);
                const res = secondaryDb.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after a collection of the other type took its name`, function () {
                const {db, expected} = setUp(isTimeseries);
                assert(db[collName].drop());
                createWithData(db, !isTimeseries);
                assertLatestType(db, collectionType(!isTimeseries));
                const res = db.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });

            it(`validates a ${type} collection after the collection was re-created with other records and indexes`, function () {
                const {db, expected} = setUp(isTimeseries);
                assert(db[collName].drop());
                createWithData(db, isTimeseries);
                // A new meta value, so a timeseries collection gets a new bucket.
                assert.commandWorked(
                    db[collName].insertOne({t: ISODate("2026-02-10T18:31:35.788Z"), m: 3, a: 20}),
                );
                assert.commandWorked(db[collName].createIndex({b: 1}));
                assertRecreatedWithOtherData(db, isTimeseries, expected);
                const res = db.runCommand({validate: collName, background: true});
                assertValidatedSnapshot(res, expected);
            });
        }
    });
});
