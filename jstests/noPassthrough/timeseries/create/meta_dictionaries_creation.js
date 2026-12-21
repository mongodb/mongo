/**
 * Verifies that creating a meta sorted time-series collection creates empty metadata dictionaries
 * on both a standalone and a single-member replica set.
 * TODO SERVER-142234: Move this test to core once $_internalReadContainer can read from meta dictionary containers.
 *
 * @tags: [
 *   requires_persistence,
 *   requires_wiredtiger,
 * ]
 */
import {TimeseriesTest} from "jstests/core/timeseries/libs/timeseries.js";
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {getUUIDFromListCollections} from "jstests/libs/uuid_util.js";

describe("time-series metadata dictionary creation on a standalone", function () {
    let conn;
    let testDB;

    beforeEach(function () {
        conn = MongoRunner.runMongod({
            setParameter: {featureFlagTimeseriesMetaSortedBuckets: true},
        });
        assert.neq(null, conn);
        testDB = conn.getDB(jsTestName());
    });

    afterEach(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
            conn = null;
        }
    });

    it("creates empty dictionaries for a collection with a meta field", function () {
        const options = {timeseries: {timeField: "t", metaField: "m"}};
        assert.commandWorked(testDB.createCollection("with_meta", options));
        const uuid = getUUIDFromListCollections(testDB, "with_meta");
        assert.commandWorked(testDB.createCollection("with_meta", options));
        assert.eq(uuid, getUUIDFromListCollections(testDB, "with_meta"));

        const dbpath = conn.dbpath;
        MongoRunner.stopMongod(conn);
        conn = null;
        const dictionaries = TimeseriesTest.readMetaDictionaries(dbpath, uuid);
        assert.docEq([], dictionaries.forward);
        assert.docEq([], dictionaries.reverse);
    });

    it("creates empty dictionaries for a collection without a meta field", function () {
        const options = {timeseries: {timeField: "t"}};
        assert.commandWorked(testDB.createCollection("without_meta", options));
        const uuid = getUUIDFromListCollections(testDB, "without_meta");
        assert.commandWorked(testDB.createCollection("without_meta", options));
        assert.eq(uuid, getUUIDFromListCollections(testDB, "without_meta"));

        const dbpath = conn.dbpath;
        MongoRunner.stopMongod(conn);
        conn = null;
        const dictionaries = TimeseriesTest.readMetaDictionaries(dbpath, uuid);
        assert.docEq([], dictionaries.forward);
        assert.docEq([], dictionaries.reverse);
    });
});

describe("time-series metadata dictionary creation on a primary", function () {
    let rst;
    let primary;
    let testDB;

    beforeEach(function () {
        rst = new ReplSetTest({
            nodes: 1,
            nodeOptions: {setParameter: {featureFlagTimeseriesMetaSortedBuckets: true}},
        });
        rst.startSet();
        rst.initiate();
        primary = rst.getPrimary();
        testDB = primary.getDB(jsTestName());
    });

    afterEach(function () {
        if (rst) {
            rst.stopSet();
            rst = null;
        }
    });

    it("creates empty dictionaries for a collection with a meta field", function () {
        const options = {timeseries: {timeField: "t", metaField: "m"}};
        assert.commandWorked(testDB.createCollection("with_meta", options));
        const uuid = getUUIDFromListCollections(testDB, "with_meta");
        assert.commandWorked(testDB.createCollection("with_meta", options));
        assert.eq(uuid, getUUIDFromListCollections(testDB, "with_meta"));

        const dbpath = rst.getDbPath(primary);
        rst.stop(primary);
        const dictionaries = TimeseriesTest.readMetaDictionaries(dbpath, uuid);
        assert.docEq([], dictionaries.forward);
        assert.docEq([], dictionaries.reverse);
    });

    it("creates empty dictionaries for a collection without a meta field", function () {
        const options = {timeseries: {timeField: "t"}};
        assert.commandWorked(testDB.createCollection("without_meta", options));
        const uuid = getUUIDFromListCollections(testDB, "without_meta");
        assert.commandWorked(testDB.createCollection("without_meta", options));
        assert.eq(uuid, getUUIDFromListCollections(testDB, "without_meta"));

        const dbpath = rst.getDbPath(primary);
        rst.stop(primary);
        const dictionaries = TimeseriesTest.readMetaDictionaries(dbpath, uuid);
        assert.docEq([], dictionaries.forward);
        assert.docEq([], dictionaries.reverse);
    });
});
