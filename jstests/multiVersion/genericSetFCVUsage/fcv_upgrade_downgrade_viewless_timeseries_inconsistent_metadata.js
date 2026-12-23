/**
 * Tests that setFCV succeeds even when some timeseries collections have metadata inconsistencies.
 *
 * TODO (SERVER-116499): Remove this file once 9.0 becomes last LTS.
 *
 * @tags: [
 *   requires_timeseries,
 *   uses_parallel_shell,
 * ]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

if (lastLTSFCV != "8.0") {
    jsTest.log.info("Skipping test because last LTS FCV is no longer 8.0");
    quit();
}

const st = new ShardingTest({shards: 1, rs: {nodes: 1}});

const dbName = jsTestName();
const db = st.s.getDB(dbName);
const adminDB = st.s.getDB("admin");

assert(FeatureFlagUtil.isPresentAndEnabled(db, "CreateViewlessTimeseriesCollections"));
assert.commandWorked(
    st.s.adminCommand({enableSharding: dbName, primaryShard: st.shard0.shardName}),
);

// Checks if collection is in viewless format.
function isViewlessTimeseriesFormat(collName) {
    const collInfo = db.getCollectionInfos({name: collName})[0];
    const bucketsExists =
        adminDB
            .getSiblingDB(dbName)
            .getCollection("system.buckets." + collName)
            .exists() !== null;
    return collInfo && collInfo.options && collInfo.options.timeseries && !bucketsExists;
}

// Runs setFCV, calling 'duringPause1' and 'duringPause2' while the timeseries conversion loop is
// paused after its first and second enumeration respectively.
function setFCVWithTwoPauses(fcv, duringPause1, duringPause2) {
    const fpName = "hangAfterEnumeratingTimeseriesCollectionsForFCV";
    const fpPause1 = configureFailPoint(st.configRS.getPrimary(), fpName);
    const awaitSetFCV = startParallelShell(
        funWithArgs(function (fcv) {
            assert.commandWorked(
                db.adminCommand({setFeatureCompatibilityVersion: fcv, confirm: true}),
            );
        }, fcv),
        st.s.port,
    );
    fpPause1.wait();
    duringPause1();
    // Let the paused pass resume and pause again on the next one.
    const fpPause2 = configureFailPoint(st.configRS.getPrimary(), fpName, {}, {skip: 1});
    fpPause2.wait();
    duringPause2();
    fpPause2.off();
    awaitSetFCV();
}

const validTsCollName = "validTs";
const regularCollName = "regularColl";
const inconsistentCollName = "system.buckets." + regularCollName;
const primaryShard = st.rs0.getPrimary();
const shardDB = primaryShard.getDB(dbName);

jsTest.log.info("Downgrading FCV to lastLTS to create legacy timeseries collections");
assert.commandWorked(
    adminDB.runCommand({setFeatureCompatibilityVersion: lastLTSFCV, confirm: true}),
);

jsTest.log.info("Creating valid timeseries collection in legacy format");
assert.commandWorked(
    db.createCollection(validTsCollName, {
        timeseries: {timeField: "t", metaField: "m"},
    }),
);
assert.commandWorked(db[validTsCollName].insertOne({t: ISODate(), m: 1, value: "valid"}));

// Create a regular collection.
assert.commandWorked(db.createCollection(regularCollName));

// Create the orphan system.buckets collection.
const createBucketsOp = {
    op: "c",
    ns: dbName + ".$cmd",
    o: {
        create: inconsistentCollName,
        clusteredIndex: true,
        timeseries: {
            timeField: "t",
            granularity: "seconds",
            bucketMaxSpanSeconds: 3600,
        },
    },
};
assert.commandWorked(shardDB.runCommand({applyOps: [createBucketsOp]}));

// Create a plain view whose name matches an orphan system.buckets collection (e.g. after a
// system.buckets collection gets renamed under an existing view's name).
const plainViewName = "plainView";
const plainViewBucketsName = "system.buckets." + plainViewName;
assert.commandWorked(db.createView(plainViewName, regularCollName, []));
assert.commandWorked(
    shardDB.runCommand({
        applyOps: [{...createBucketsOp, o: {...createBucketsOp.o, create: plainViewBucketsName}}],
    }),
);

// Legacy timeseries collections used to briefly put a plain view on 'raceTs' during the upgrade.
assert.commandWorked(db.createCollection("raceTs", {timeseries: {timeField: "t"}}));
assert.commandWorked(db.createCollection("raceSource", {timeseries: {timeField: "t"}}));
assert.commandWorked(db.raceSource.insertMany([{t: ISODate()}, {t: ISODate()}]));

jsTest.log.info("Attempting FCV upgrade, this should succeed despite the metadata inconsistency");
setFCVWithTwoPauses(
    latestFCV,
    () => {
        // 'raceTs' becomes a plain view backed by the legacy buckets of 'raceSource'.
        assert(db.raceTs.drop());
        assert.commandWorked(db.createView("raceTs", regularCollName, []));
        const renameBucketsOp = {
            op: "c",
            ns: dbName + ".$cmd",
            o: {
                renameCollection: dbName + ".system.buckets.raceSource",
                to: dbName + ".system.buckets.raceTs",
            },
        };
        assert.commandWorked(shardDB.runCommand({applyOps: [renameBucketsOp]}));
    },
    () => {
        // The plain view goes away, leaving convertible legacy buckets under 'raceTs'.
        assert.commandWorked(db.runCommand({drop: "raceTs"}));
    },
);

jsTest.log.info("Verifying valid collection was converted to viewless format");
assert.eq(true, isViewlessTimeseriesFormat(validTsCollName));

jsTest.log.info("Verifying regular collection remains non-timeseries and orphan buckets are kept");
const regularCollInfo = db.getCollectionInfos({name: regularCollName})[0];
assert(regularCollInfo);
assert(!regularCollInfo.options?.timeseries);
assert.neq(null, adminDB.getSiblingDB(dbName).getCollection(inconsistentCollName).exists());

jsTest.log.info("Verifying plain view and its orphan buckets collection are kept");
const plainViewInfo = db.getCollectionInfos({name: plainViewName})[0];
assert.eq("view", plainViewInfo?.type, "expected a view", {plainViewInfo});
assert.neq(null, adminDB.getSiblingDB(dbName).getCollection(plainViewBucketsName).exists());

jsTest.log.info("Verifying the collection that was briefly a plain view was converted");
assert.eq(true, isViewlessTimeseriesFormat("raceTs"));
assert.eq(2, db.raceTs.countDocuments({}));

jsTest.log.info("Verifying bypass parameter allowDirectSystemBucketsAccess works");
assert.commandFailedWithCode(
    db.runCommand({count: inconsistentCollName}),
    ErrorCodes.CommandNotSupportedOnLegacyTimeseriesBucketsNamespace,
);

assert.commandWorked(
    primaryShard.adminCommand({setParameter: 1, allowDirectSystemBucketsAccess: true}),
);
assert.commandWorked(db.runCommand({count: inconsistentCollName}));

// cleanup
assert.commandWorked(
    primaryShard.adminCommand({setParameter: 1, allowDirectSystemBucketsAccess: false}),
);
assert.commandWorked(db.dropDatabase());

jsTest.log.info("Attempting FCV downgrade while 'raceTs' is briefly a plain view");
assert.commandWorked(db.createCollection(regularCollName));
assert.commandWorked(db.createCollection("raceTs", {timeseries: {timeField: "t"}}));
assert.commandWorked(db.createCollection("raceSource", {timeseries: {timeField: "t"}}));
assert.commandWorked(db.raceSource.insertMany([{t: ISODate()}, {t: ISODate()}]));
setFCVWithTwoPauses(
    lastLTSFCV,
    () => {
        // 'raceTs' becomes a plain view and 'raceSource' is moved out of this pass's list.
        assert(db.raceTs.drop());
        assert.commandWorked(db.createView("raceTs", regularCollName, []));
        assert.commandWorked(db.raceSource.renameCollection("raceParked"));
    },
    () => {
        // The plain view goes away and a viewless collection is back under 'raceTs'.
        assert.commandWorked(db.runCommand({drop: "raceTs"}));
        assert.commandWorked(db.raceParked.renameCollection("raceTs"));
    },
);

jsTest.log.info("Verifying the collection that was briefly a plain view was converted");
assert.neq(null, adminDB.getSiblingDB(dbName).getCollection("system.buckets.raceTs").exists());
assert.eq(2, db.raceTs.countDocuments({}));
assert.commandWorked(db.dropDatabase());

st.stop();
