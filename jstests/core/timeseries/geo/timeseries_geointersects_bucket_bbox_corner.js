/**
 * A $geoIntersects query for a point on the boundary of a bucket's control.min/control.max bounding
 * rectangle must still find that point. $_internalBucketGeoWithin has the potential to be off by one
 * ulp due to rounding errors converting to and from S2 points.
 *
 * @tags: [
 *   # Time series geo functionality requires pipeline optimization
 *   requires_pipeline_optimization,
 *   requires_timeseries,
 *   # Older binaries lack the S2 seam fix and miss the corner point.
 *   requires_fcv_91,
 * ]
 */

import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";

const minCorner = [-45, -73.686];
const maxCorner = [162.627, 4.008];

const boundaryPoints = {
    "corner at minLng and maxLat": [-45, 4.008],
    "corner at maxLng and minLat": [162.627, -73.686],
    "point on the minLng edge": [-45, -10],
    "point on the maxLng edge": [162.627, -10],
    "point on the maxLat edge": [100, 4.008],
    "point on the minLat edge": [100, -73.686],
};

function point(coordinates) {
    return {type: "Point", coordinates};
}

describe("$geoIntersects on points on a timeseries bucket's bounding rectangle", function () {
    let tsColl;
    let ctrlColl;

    beforeEach(function () {
        tsColl = db.getCollection(jsTestName() + "_ts");
        ctrlColl = db.getCollection(jsTestName() + "_ctrl");
        tsColl.drop();
        ctrlColl.drop();
        assert.commandWorked(
            db.createCollection(tsColl.getName(), {timeseries: {timeField: "t", metaField: "m"}}),
        );
        assert.commandWorked(tsColl.createIndex({loc: "2dsphere", m: 1}));
        assert.commandWorked(ctrlColl.createIndex({loc: "2dsphere", m: 1}));
    });

    afterEach(function () {
        tsColl.drop();
        ctrlColl.drop();
    });

    function insertAll(coordinatesList) {
        // Same meta and timestamps within one hour, so everything lands in a single bucket.
        const baseMs = ISODate("2000-11-29T23:42:10Z").getTime();
        const docs = coordinatesList.map((coordinates, i) => ({
            t: new Date(baseMs + i * 1000),
            m: "geo",
            loc: point(coordinates),
        }));
        assert.commandWorked(tsColl.insertMany(docs));
        assert.commandWorked(ctrlColl.insertMany(docs));
    }

    function assertFindsPoint(coordinates) {
        const pipeline = [{$match: {loc: {$geoIntersects: {$geometry: point(coordinates)}}}}];
        const ctrlCount = ctrlColl.aggregate(pipeline).itcount();
        assert.gte(ctrlCount, 1, "control collection should match", {coordinates});
        const tsCount = tsColl.aggregate(pipeline).itcount();
        assert.eq(ctrlCount, tsCount, "timeseries collection missed the point", {coordinates});
    }

    for (const [name, coordinates] of Object.entries(boundaryPoints)) {
        it("finds the " + name + " when it is the only extra point", function () {
            insertAll([minCorner, maxCorner, coordinates]);
            assertFindsPoint(coordinates);
        });
    }

    it("finds every box-defining and boundary point in a single bucket", function () {
        const all = [minCorner, maxCorner, ...Object.values(boundaryPoints)];
        insertAll(all);
        for (const coordinates of all) {
            assertFindsPoint(coordinates);
        }
    });

    it("still returns nothing for a point clearly outside the bucket", function () {
        insertAll([minCorner, maxCorner]);
        const pipeline = [{$match: {loc: {$geoIntersects: {$geometry: point([-60, 30])}}}}];
        assert.eq(0, ctrlColl.aggregate(pipeline).itcount());
        assert.eq(0, tsColl.aggregate(pipeline).itcount());
    });
});
