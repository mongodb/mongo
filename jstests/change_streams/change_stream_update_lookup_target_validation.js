/**
 * Verifies the spec validation of the internal 'updateLookupTarget' option.
 *
 * @tags: [
 *   uses_change_streams,
 * ]
 */

import {
    assertDropAndRecreateCollection,
    assertDropCollection,
} from "jstests/libs/collection_drop_recreate.js";
import {after, before, describe} from "jstests/libs/mochalite.js";
import {itNotInMultiversion} from "jstests/libs/query/change_stream_util.js";

describe("updateLookupTarget validation", function () {
    const collName = jsTestName();

    const runChangeStreamCommand = (spec) => {
        const res = db.runCommand({
            aggregate: collName,
            pipeline: [{$changeStream: spec}],
            cursor: {},
        });
        if (res.ok) {
            new DBCommandCursor(db, res).close();
        }
        return res;
    };

    before(function () {
        assertDropAndRecreateCollection(db, collName);
    });

    after(function () {
        assertDropCollection(db, collName);
    });

    itNotInMultiversion("requires fullDocument: 'updateLookup'", function () {
        assert.commandFailedWithCode(
            runChangeStreamCommand({fullDocument: "required", updateLookupTarget: "uuid"}),
            13996800,
        );
    });

    itNotInMultiversion(
        "is mutually exclusive with matchCollectionUUIDForUpdateLookup",
        function () {
            assert.commandFailedWithCode(
                runChangeStreamCommand({
                    fullDocument: "updateLookup",
                    matchCollectionUUIDForUpdateLookup: true,
                    updateLookupTarget: "namespace",
                }),
                13996802,
            );
        },
    );
});
