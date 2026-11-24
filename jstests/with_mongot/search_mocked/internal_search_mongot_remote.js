/**
 * Tests for the `$search` aggregation pipeline stage.
 *
 * Mock-only: the malformed-response validation cases (invalid $searchScoreDetails values) must stay
 * mocked, since real mongot cannot produce them. The success-path cases (basic search, searchScore,
 * searchScoreDetails, and multi-batch coverage) live in e2e/search/search.js and
 * e2e/search/search_metadata.js.
 */
import {assertCreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {getUUIDFromListCollections} from "jstests/libs/uuid_util.js";
import {
    mongotCommandForQuery,
    MongotMock,
    mongotResponseForBatch,
} from "jstests/with_mongot/mongotmock/lib/mongotmock.js";

const dbName = "test";
const collName = "internal_search_mongot_remote";
const collNS = dbName + "." + collName;

// Start mock mongot.
const mongotMock = new MongotMock();
mongotMock.start();
const mockConn = mongotMock.getConnection();

// Start mongod.
const conn = MongoRunner.runMongod({
    setParameter: {mongotHost: mockConn.host},
    verbose: 1,
});
const testDB = conn.getDB(dbName);
assertCreateCollection(testDB, collName);
const collUUID = getUUIDFromListCollections(testDB, collName);

const coll = testDB.getCollection(collName);
coll.insert({_id: 0});

// mongod fails cleanly when a non-object value is provided to $searchScoreDetails.
{
    const mongotQuery = {scoreDetails: true};
    const cursorId = NumberLong(123);
    const pipeline = [
        {$search: mongotQuery},
        {$project: {_id: 1, scoreInfo: {$meta: "searchScoreDetails"}}},
    ];
    const mongotResponseBatch = [{_id: 0, $searchScoreDetails: "great score"}];
    const responseOk = 1;

    const history = [
        {
            expectedCommand: mongotCommandForQuery({
                query: mongotQuery,
                collName: collName,
                db: dbName,
                collectionUUID: collUUID,
            }),
            response: mongotResponseForBatch(
                mongotResponseBatch,
                NumberLong(0),
                collNS,
                responseOk,
            ),
        },
    ];
    mongotMock.setMockResponses(history, cursorId);
    const res = assert.throws(() => testDB[collName].aggregate(pipeline));

    // The aggregate should fail ($searchScoreDetails only accepts objects).
    assert.commandFailedWithCode(res, [10065, 7856603, 8107800]);
}

mongotMock.stop();
MongoRunner.stopMongod(conn);
