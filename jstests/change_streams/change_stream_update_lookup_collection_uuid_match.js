/**
 * Verifies that a $match on the internal collectionUUID field is not reordered across
 * updateLookup's post-image stage, which would observe the UUID before it is stripped.
 *
 * @tags: [
 *   change_stream_does_not_expect_txns,
 *   # The UUID-keyed modes in this matrix are mongod-only; the whole file is skipped against
 *   # mongos rather than checking the same condition in every case.
 *   assumes_against_mongod_not_mongos,
 * ]
 */
import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {itNotInMultiversion, withChangeStreamTest} from "jstests/libs/query/change_stream_util.js";

describe("change stream updateLookup with a match on collectionUUID", function () {
    const testDB = db.getSiblingDB(jsTestName());
    const collName = "coll";
    const options = [
        {fullDocument: "updateLookup"},
        {fullDocument: "updateLookup", updateLookupTarget: "uuid"},
        {fullDocument: "updateLookup", updateLookupTarget: "namespaceAndUUID"},
        {fullDocument: "updateLookup", matchCollectionUUIDForUpdateLookup: true},
    ];
    let coll;

    before(function () {
        coll = assertDropAndRecreateCollection(testDB, collName);
        for (let id = 1; id <= options.length; ++id) {
            assert.commandWorked(coll.insert({_id: id, v: 0}));
        }
    });

    after(function () {
        assertDropCollection(testDB, collName);
    });

    options.forEach((changeStreamOptions, index) => {
        itNotInMultiversion(`keeps the match after the post-image stage for ${index}`, function () {
            withChangeStreamTest(testDB, (cst) => {
                const cursor = cst.startWatchingChanges({
                    pipeline: [
                        {$changeStream: changeStreamOptions},
                        {$match: {collectionUUID: {$exists: false}}},
                    ],
                    collection: collName,
                    aggregateOptions: {cursor: {batchSize: 0}},
                });
                const docId = index + 1;

                assert.commandWorked(coll.update({_id: docId}, {$set: {v: 1}}));
                FixtureHelpers.awaitLastOpCommitted(testDB);

                cst.assertNextChangesEqual({
                    cursor,
                    expectedChanges: [
                        {
                            operationType: "update",
                            ns: {db: testDB.getName(), coll: collName},
                            documentKey: {_id: docId},
                            fullDocument: {_id: docId, v: 1},
                        },
                    ],
                });
            });
        });
    });
});
