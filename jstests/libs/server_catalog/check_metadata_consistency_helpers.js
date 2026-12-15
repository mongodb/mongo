export var MetadataConsistencyChecker = (function () {
    const isLowSeveritySessionsUUIDMismatch = ({type, details, severity}) => {
        if (severity !== "low" || details.namespace !== "config.system.sessions") {
            return false;
        }
        if (type === "CollectionUUIDMismatch") {
            return true;
        }
        if (type !== "CollectionOptionsMismatch" || details.options.length < 2) {
            return false;
        }

        // The cross-shard options check also compares UUIDs stored in the collection options.
        const [
            {
                options: {uuid: firstUUID, ...firstOptions},
            },
            ...others
        ] = details.options;
        if (firstUUID === undefined) {
            return false;
        }
        let uuidMismatch = false;
        for (const {
            options: {uuid, ...options},
        } of others) {
            if (uuid === undefined || bsonWoCompare(options, firstOptions) !== 0) {
                return false;
            }
            if (bsonWoCompare({uuid}, {uuid: firstUUID}) !== 0) {
                uuidMismatch = true;
            }
        }
        return uuidMismatch;
    };

    const run = (mongos) => {
        const adminDB = mongos.getDB("admin");

        // The isTransientError() function is responsible for setting an error as transient and
        // abort the metadata consistency check to be retried in the future.
        const isTransientError = function (e) {
            // In ingress gRPC, terminated streams are surfaced to the client as CallbackCanceled,
            // even when the underlying cause is a network error.
            // Treat this as transient for gRPC so metadata consistency hooks don’t fail spuriously.
            if (mongos.isGRPC() && e.code == ErrorCodes.CallbackCanceled) {
                jsTest.log("Treating `CallbackCanceled` as transient for gRPC streams!");
                return true;
            }

            const isStepdownSuite =
                Boolean(TestData.runningWithShardStepdowns) ||
                Boolean(TestData.runningWithStepdowns);
            if (isStepdownSuite && e.code === ErrorCodes.CallbackCanceled) {
                // Metadata consistency check can fail with CallbackCanceled if a node gets
                // killed or steps down while the check is establishing cursors on it.
                return true;
            }

            if (
                ErrorCodes.isRetriableError(e.code) ||
                ErrorCodes.isInterruption(e.code) ||
                ErrorCodes.isNetworkTimeoutError(e.code)
            ) {
                return true;
            }

            // TODO SERVER-78117: Remove once checkMetadataConsistency command is robust to
            // ShardNotFound
            if (e.code === ErrorCodes.ShardNotFound) {
                // Metadata consistency check can fail with ShardNotFound if the router's
                // ShardRegistry reloads after choosing which shards to target and a chosen
                // shard is no longer in the cluster.
                return true;
            }

            // TODO (SERVER-83881): Remove once checkMetadataConsistency can authenticate before
            // running.
            if (e.code === ErrorCodes.Unauthorized) {
                // Metadata consistency check fails with Unauthorized if the test enables the
                // authentication as the command run on a dedicated non-authenticated shell.
                return true;
            }

            if (e.code === ErrorCodes.FailedToSatisfyReadPreference) {
                // Metadata consistency check can fail with FailedToSatisfyReadPreference error
                // response when the primary of the shard is permanently down.
                return true;
            }

            return false;
        };

        const checkMetadataConsistency = function () {
            jsTest.log("Started metadata consistency check");

            let checkOptions = {};
            // TODO SERVER-75675 unconditionally perform index consistency checks and
            // remove the skip flag from all tests
            if (!jsTest.options().skipCheckingIndexesConsistentAcrossCluster) {
                checkOptions["checkIndexes"] = true;
            } else {
                jsTest.log.info("Skipping index consistency check across the cluster");
            }

            let inconsistencies = adminDB.checkMetadataConsistency(checkOptions).toArray();

            // Since bucket collections are not created atomically with their view, it may happen
            // that checkMetadataConsistency interleaves with the creation steps in case of stepdown
            const isStepdownSuite =
                Boolean(TestData.runningWithShardStepdowns) ||
                Boolean(TestData.runningWithStepdowns);
            if (isStepdownSuite) {
                for (let i = inconsistencies.length - 1; i >= 0; i--) {
                    if (inconsistencies[i].type == "MalformedTimeseriesBucketsCollection") {
                        inconsistencies.splice(i, 1); // Remove inconsistency
                    }
                }
            }

            // When we are dropping the sessions collection in the background, we may see
            // inconsistencies if CMC interleaves with the non-atomic, non-guarded manual drop.
            // Note that we check TestData here rather than jsTestOptions because this option is
            // used in passthroughs which use the python class of this hook and thus we pass
            // arguments via the suite + testData.
            // Also note that the DropSessionCollection hook will run manually the cmc before and after the drop.
            const isSessionsCollectionDropSuite = Boolean(TestData.backgroundSessionCollectionDrop);
            if (isSessionsCollectionDropSuite) {
                for (let i = inconsistencies.length - 1; i >= 0; i--) {
                    if (inconsistencies[i].details.namespace == "config.system.sessions") {
                        inconsistencies.splice(i, 1); // Remove inconsistency
                    }
                }
            }

            // Dropping config.system.sessions can leave a low-severity UUID mismatch.
            // The hook sets this flag to let the CMC bypass it.
            if (TestData.allowLowSeveritySessionsCollectionUUIDMismatch) {
                inconsistencies = inconsistencies.filter(
                    (inconsistency) => !isLowSeveritySessionsUUIDMismatch(inconsistency),
                );
            }

            assert.eq(
                0,
                inconsistencies.length,
                `Found metadata inconsistencies: ${tojson(inconsistencies)}`,
            );

            jsTest.log("Completed metadata consistency check");
        };

        try {
            checkMetadataConsistency();
        } catch (e) {
            let errorWithCode = "Code: " + e.code + ", Message: " + e;
            if (isTransientError(e)) {
                jsTest.log(`Aborted metadata consistency check due to retriable error: ${e}`);
            } else if (e.code === ErrorCodes.LockBusy) {
                const buildInfo = adminDB.getServerBuildInfo();
                const slowBuild =
                    buildInfo.isAddressSanitizerActive() ||
                    buildInfo.isThreadSanitizerActive() ||
                    buildInfo.isDebug();
                if (TestData.allowCheckMetadataConsistencyLockBusy) {
                    jsTest.log.info(
                        "Ignoring LockBusy on checkMetadataConsistency due to the can_exceed_ddl_lock_timeout tag",
                    );
                } else if (slowBuild) {
                    jsTest.log(
                        `Ignoring LockBusy error on checkMetadataConsistency because we are running with very slow build (e.g. ASAN enabled)`,
                    );
                } else {
                    jsTest.log(
                        "Caught error during check metadata consistency hook: " + errorWithCode,
                    );
                    throw e;
                }
            } else if (e.code === ErrorCodes.ConflictingOperationInProgress) {
                // If this were an unexpected collection disappearance, the test would tassert so
                // simply accept the error here.
                jsTest.log(
                    "Ignoring ConflictingOperationInProgress error during checkMetadataConsistency",
                );
            } else {
                // For all the other errors re-throw the exception
                jsTest.log("Caught error during check metadata consistency hook: " + errorWithCode);
                throw e;
            }
        }
    };

    return {
        run: run,
    };
})();
