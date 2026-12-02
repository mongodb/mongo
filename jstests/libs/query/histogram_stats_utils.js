/**
 * Helpers for reading the histograms that `analyze` persists in the `histogram` field of the
 * single-field statistics documents in <db>.system.stats.fieldStats.
 */
import {extractUUIDFromObject, getUUIDFromListCollections} from "jstests/libs/uuid_util.js";

function fieldStatsColl(db) {
    return db.getCollection("system.stats.fieldStats");
}

/**
 * Returns the histogram documents of the collection 'collName' as {_id: <path>, statistics: {...}},
 * sorted by path. 'statistics' holds the documents/sampleRate, the basic counts and the scalar and
 * array histograms.
 */
export function findHistogramDocs(db, collName) {
    const uuid = extractUUIDFromObject(getUUIDFromListCollections(db, collName));
    const prefix = `1|${uuid}|`;
    const kCollationHashSuffixLength = 1 + 32; // Delimiter and the hex-encoded 128-bit hash.
    return fieldStatsColl(db)
        .find({_id: {$gte: prefix, $lt: prefix + "￿"}, histogram: {$exists: true}})
        .toArray()
        .map((doc) => {
            const {sampleRate, basicStatistics, scalarHistogram, arrayStatistics} = doc.histogram;
            const statistics = {
                documents: basicStatistics.documentCount,
                sampleRate,
                trueCount: basicStatistics.trueCount,
                falseCount: basicStatistics.falseCount,
                nanCount: basicStatistics.nanCount,
                emptyArrayCount: basicStatistics.emptyArrayCount,
                typeCount: basicStatistics.typeCount,
                scalarHistogram,
            };
            if (arrayStatistics !== undefined) {
                statistics.arrayStatistics = arrayStatistics;
            }
            return {_id: doc._id.slice(prefix.length, -kCollationHashSuffixLength), statistics};
        })
        .sort((a, b) => (a._id < b._id ? -1 : a._id > b._id ? 1 : 0));
}

/** Returns the histogram document of 'path' (see findHistogramDocs()), or null. */
export function findHistogramDoc(db, collName, path) {
    return findHistogramDocs(db, collName).find((doc) => doc._id === path) ?? null;
}

/**
 * Removes the persisted statistics of the collection 'collName', or of the whole database if
 * 'collName' is omitted.
 */
export function dropHistograms(db, collName) {
    if (collName === undefined) {
        fieldStatsColl(db).drop();
        return;
    }
    const uuid = extractUUIDFromObject(getUUIDFromListCollections(db, collName));
    const prefix = `1|${uuid}|`;
    assert.commandWorked(
        fieldStatsColl(db).deleteMany({_id: {$gte: prefix, $lt: prefix + "\uffff"}}),
    );
}
