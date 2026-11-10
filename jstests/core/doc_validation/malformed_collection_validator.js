/**
 * A collection whose validator failed to parse retains it and rejects writes until collMod
 * replaces it. On 8.0, run only against standalone fixtures.
 * @tags: [
 *   # 8.0 passthrough helpers cannot safely configure this node-local failpoint across fixtures.
 *   assumes_standalone_mongod,
 *   not_allowed_with_signed_security_token,
 *   does_not_support_stepdowns,
 *   # Newly added shards would not have the node-local failpoint enabled.
 *   assumes_stable_shard_list,
 *   requires_non_retryable_commands,
 *   requires_fcv_80,
 *   incompatible_with_views,
 *   exclude_from_timeseries_crud_passthrough,
 * ]
 */
import {assertCreateCollection, assertDropCollection} from "jstests/libs/collection_drop_recreate.js";
import {configureFailPointForRS} from "jstests/libs/fail_point_util.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {OverrideHelpers} from "jstests/libs/override_methods/override_helpers.js";

// Invalid because '*' is a quantifier that does not follow a repeatable item.
const malformedValidator = {email: {$regex: "^*"}};
const kValidatorParseErrorCode = 51091;
const collName = jsTestName();
const document = {email: "x@example.com"};

assertDropCollection(db, collName);
for (const testCase of ["malformed", "unrelated", "valid", "invalid"]) {
    const failPoint = OverrideHelpers.withPreOverrideRunCommand(() => {
        const clusterDbs = TestData.fixtureClusterConnectionStrings
            ? TestData.fixtureClusterConnectionStrings.map((uri) => connect(uri))
            : [db];
        const primaries = clusterDbs.flatMap((clusterDb) =>
            FixtureHelpers.mapOnEachShardNode({
                db: clusterDb,
                primaryNodeOnly: true,
                func: (primaryDb) => primaryDb.getMongo(),
            }),
        );
        return configureFailPointForRS(primaries, "allowSettingMalformedCollectionValidators", {
            parseValidator: true,
        });
    });
    try {
        const coll = assertCreateCollection(db, collName, {validator: malformedValidator});
        assert.docEq(db.getCollectionInfos({name: collName})[0].options.validator, malformedValidator);
        assert.commandFailedWithCode(coll.insert(document), kValidatorParseErrorCode);

        if (testCase === "unrelated") {
            const unrelated = db[collName + "_unrelated"];
            try {
                assert.commandWorked(unrelated.insert(document));
            } finally {
                assertDropCollection(db, unrelated.getName());
            }
        } else if (testCase === "valid" || testCase === "invalid") {
            const validValidator = {email: {$regex: "^[^@]+@[^@]+$"}};
            assert.commandWorked(db.runCommand({collMod: collName, validator: validValidator}));
            assert.docEq(db.getCollectionInfos({name: collName})[0].options.validator, validValidator);
            if (testCase === "valid") {
                assert.commandWorked(coll.insert(document));
                assert.eq(coll.countDocuments({}), 1);
            } else {
                assert.commandFailedWithCode(coll.insert({email: "x"}), ErrorCodes.DocumentValidationFailure);
                assert.eq(coll.countDocuments({}), 0);
            }
        }
    } finally {
        try {
            // Keep the failpoint armed while migrations may recreate the malformed validator.
            assertDropCollection(db, collName);
        } finally {
            OverrideHelpers.withPreOverrideRunCommand(() => failPoint.off());
        }
    }
}
