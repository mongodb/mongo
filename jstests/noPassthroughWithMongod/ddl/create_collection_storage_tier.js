/**
 * Tests the 'storageTier' create parameter.
 *
 * @tags: [
 *   requires_wiredtiger,
 * ]
 */
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {PersistenceProviderUtil} from "jstests/libs/server-rss/persistence_provider_util.js";

// Testing storage tier create parameter
let storageTierCollIndex = 0;
function getCollectionName() {
    return "with_storage_tier" + storageTierCollIndex++;
}

const storageTierFlagsEnabled = FeatureFlagUtil.isPresentAndEnabled(
    db,
    "CreateSupportsStorageTierOptions",
);

if (
    storageTierFlagsEnabled &&
    !TestData.isRunningFCVUpgradeDowngradeSuite &&
    // The storage tier tests use setParameter, which is not failover tolerant.
    !TestData.runningWithStepdowns
) {
    function getConfigString(collectionName) {
        const listCollResult = assert.commandWorked(
            db.runCommand({listCollections: 1, filter: {name: collectionName}}),
        ).cursor.firstBatch[0];
        if (
            listCollResult.options.storageEngine &&
            listCollResult.options.storageEngine.wiredTiger
        ) {
            return listCollResult.options.storageEngine.wiredTiger.configString;
        }

        // No configString found, return empty string
        // This happens when the collection is created without specifying storage engine options or
        // when default options are used, like `storageTier: {collection: "hot"}`.
        return "";
    }

    // Create hot collection should always succeed
    let collName = getCollectionName();
    assert.commandWorked(db.createCollection(collName, {storageTier: {collection: "hot"}}));
    assert(!getConfigString(collName).includes("disaggregated")); // hot is the default, no option set

    // Test valid values for storageTier.collection and/or storageTier.indexes
    const storageTierSettable = PersistenceProviderUtil.allNodesHavePropertyWithValue(
        db,
        "supportsColdCollections",
        true,
    );
    if (storageTierSettable) {
        // The allowlist rejects 'disaggregated', which the server sets itself. Disable it so the
        // tests below can set the option through a config string.
        assert.commandWorked(
            db.adminCommand({setParameter: 1, wiredTigerDisableSecureConfigStringHandling: true}),
        );

        // Create cold collection
        collName = getCollectionName();
        assert.commandWorked(db.createCollection(collName, {storageTier: {collection: "cold"}}));
        assert(getConfigString(collName).includes("disaggregated=(storage_tier=cold)"));
        assert(getConfigString(collName).includes("leaf_page_max=128KB")); // default for cold collection

        // Create cold collection (append to existing config string)
        collName = getCollectionName();
        const validOriginalConfigString = "app_metadata=(foo=bar)";
        assert.commandWorked(
            db.createCollection(collName, {
                storageTier: {collection: "cold"},
                storageEngine: {wiredTiger: {configString: validOriginalConfigString}},
            }),
        );
        assert(getConfigString(collName).includes(validOriginalConfigString));
        assert(getConfigString(collName).includes("disaggregated=(storage_tier=cold)"));

        // Cannot specify storage_tier into the config string if storageTier is already specified as a top-level option
        collName = getCollectionName();
        const disaggAlreadySetConfigString = "disaggregated=(storage_tier=cold)";
        assert.commandFailedWithCode(
            db.createCollection(collName, {
                storageTier: {collection: "cold"},
                storageEngine: {wiredTiger: {configString: disaggAlreadySetConfigString}},
            }),
            ErrorCodes.InvalidOptions,
        );

        // It is valid to specify a disaggregated config string together with storageTier if it doesn't contain storage_tier
        collName = getCollectionName();
        const disaggConfigStringWithoutStorageTier = "disaggregated=(page_log=)";
        assert.commandWorked(
            db.createCollection(collName, {
                storageTier: {collection: "cold"},
                storageEngine: {wiredTiger: {configString: disaggConfigStringWithoutStorageTier}},
            }),
        );
        assert(getConfigString(collName).includes(disaggConfigStringWithoutStorageTier));
        assert(getConfigString(collName).includes("disaggregated=(storage_tier=cold)"));

        // TODO SERVER-116438 test that setting `defaultTier` works
        assert.commandFailedWithCode(
            db.createCollection(getCollectionName(), {
                storageTier: {indexes: {defaultTier: "cold"}},
            }),
            11598800,
        );
        assert.commandFailedWithCode(
            db.createCollection(getCollectionName(), {
                storageTier: {indexes: {defaultTier: "hot"}},
            }),
            11598800,
        );
        assert.commandFailedWithCode(
            db.createCollection(getCollectionName(), {
                storageTier: {collection: "cold", indexes: {defaultTier: "hot"}},
            }),
            11598800,
        );
    } else {
        const errMsg = assert.commandFailedWithCode(
            db.createCollection(getCollectionName(), {storageTier: {collection: "cold"}}),
            ErrorCodes.BadValue,
        ).errmsg;
        assert(
            errMsg.includes(
                "Cold collections only supported when disaggregated storage is enabled",
            ),
        );
    }

    // Invalid values for storageTier, storageTier.collection and/or storageTier.indexes
    assert.commandFailed(db.createCollection(getCollectionName(), {storageTier: 100}));
    assert.commandFailed(
        db.createCollection(getCollectionName(), {storageTier: {collection: "foo"}}),
    );
    assert.commandFailed(db.createCollection(getCollectionName(), {storageTier: {indexes: "bar"}}));
    assert.commandFailed(
        db.createCollection(getCollectionName(), {storageTier: {indexes: {defaultTier: "bar"}}}),
    );
    assert.commandFailed(
        db.createCollection(getCollectionName(), {
            storageTier: {ccccollection: "hot", indexes: {defaultTier: "cold"}},
        }),
    );
    assert.commandFailed(
        db.createCollection(getCollectionName(), {
            storageTier: {collection: "hot", indexes: {defaultTierrrr: "lol"}},
        }),
    );
    assert.commandFailed(
        db.createCollection(getCollectionName(), {
            storageTier: {collection: "hot", indexes: {defaultTier: "lol"}},
        }),
    );
} else if (!storageTierFlagsEnabled && !TestData.isRunningFCVUpgradeDowngradeSuite) {
    assert.commandFailedWithCode(
        db.createCollection(getCollectionName(), {storageTier: {collection: "cold"}}),
        // We expect InvalidOptions when the storageTier option is known but
        // CreateSupportsStorageTierOptions is disabled
        ErrorCodes.InvalidOptions,
    );
}
