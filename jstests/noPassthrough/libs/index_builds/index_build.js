// Helper functions for testing index builds.

import {getTimeseriesBucketsColl} from "jstests/core/timeseries/libs/viewless_timeseries_util.js";
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {getCollectionNameFromFullNamespace} from "jstests/libs/namespace_utils.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {getRawOperationSpec, getTimeseriesCollForRawOps} from "jstests/libs/raw_operation_utils.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";
import {
    buildSupportsOtel,
    getFlatMetricsList,
    getLatestRawRecord,
    getLatestRecordsByNode,
    otelFileExportParams,
} from "jstests/noPassthrough/observability/libs/otel_metrics_file_export_helpers.js";
import {reconnect} from "jstests/replsets/rslib.js";

export const RESUME_METRICS = Object.freeze({
    started: "mongodb.serverStatus.indexBuilds.resume.started",
    succeeded: "mongodb.serverStatus.indexBuilds.resume.succeeded",
    failed: "mongodb.serverStatus.indexBuilds.resume.failed",
});
const kResumeMetricKeys = Object.fromEntries(
    Object.entries(RESUME_METRICS).map(([key, name]) => [name, key]),
);

/**
 * Reads the OTel JSONL exporter files in `metricsDir` and returns the current totals for
 * index_builds.resume.* counters as:
 *   {started: {<phase>: <count>, ...}, succeeded: {<phase>: <count>, ...}, failed: <count>}
 *
 * Unlike getLatestMetrics() in otel_file_export_helpers.js, this preserves the `phase`
 * attribute on started and succeeded so we can verify the per-phase breakdown.
 * getLatestRecordsByNode() reduces the directory to one cumulative snapshot per node, so a
 * node whose file rotated (midnight UTC or the chunk size limit) is counted exactly once.
 * Across nodes we SUM, because a step-up resume on node B is not reflected in node A's
 * counter. If `pid` is given, only that process's latest snapshot is read.
 *
 * TODO (SERVER-127030): Use getLatestMetrics or equivalent and remove this function.
 *
 * @param {string} metricsDir
 * @param {number} [pid] - Restricts the read to one process.
 * @returns {{started: Object<string, number>, succeeded: Object<string, number>, failed: number}}
 *     Per-phase started and succeeded totals (keyed by the `phase` attribute) and the
 *     cluster-wide failed total, summed across per-node snapshots.
 */
export function readResumeMetrics(metricsDir, pid = undefined) {
    const records =
        pid === undefined
            ? getLatestRecordsByNode(metricsDir)
            : [getLatestRawRecord(metricsDir, pid)];
    const result = {started: {}, succeeded: {}, failed: 0};
    for (const record of records) {
        if (!record) continue;
        for (const metric of getFlatMetricsList(record)) {
            const key = kResumeMetricKeys[metric.name];
            if (!key) continue;
            for (const dp of metric.sum?.dataPoints ?? []) {
                const n = Number(dp.asInt ?? dp.asDouble ?? 0);
                if (key === "failed") {
                    result.failed += n;
                    continue;
                }
                // Extract `phase` from attributes[key == "phase"].value.stringValue, if present.
                const phase = dp.attributes?.find((a) => a.key === "phase")?.value?.stringValue;
                if (phase) result[key][phase] = (result[key][phase] ?? 0) + n;
            }
        }
    }
    return result;
}

export var IndexBuildTest = class {
    /**
     * Starts an index build in a separate mongo shell process with given options.
     * Ensures the index build worked or failed with one of the expected failures.
     *
     * @param {Mongo} conn
     * @param {string} ns
     * @param {Object|Object[]} keyPattern
     * @param {Object} [options]
     * @param {number|number[]} [expectedFailures]
     * @param {int|string} [commitQuorum]
     * @param {Object} [authDoc]
     * @returns {Function} awaitIndexBuildShellFn
     */
    static startIndexBuild(conn, ns, keyPattern, options, expectedFailures, commitQuorum, authDoc) {
        options = options || {};
        expectedFailures = expectedFailures || [];

        const args = [ns, keyPattern, options, expectedFailures, commitQuorum, authDoc];
        let func = function (args) {
            const [ns, keyPattern, options, expectedFailures, commitQuorum, authDoc] = args;
            // If authDoc is specified, then the index build is being started on a server that has
            // auth enabled. Be sure to authenticate the new shell client with the provided
            // credentials.
            if (authDoc) {
                assert(db.getSiblingDB("admin").auth(authDoc.user, authDoc.pwd));
            }
            const keyPatterns = Array.isArray(keyPattern) ? keyPattern : [keyPattern];
            const coll = db.getMongo().getCollection(ns);
            assert.commandWorkedOrFailedWithCode(
                coll.createIndexes(keyPatterns, options, commitQuorum),
                expectedFailures,
            );
        };
        return startParallelShell(funWithArgs(func, args), conn.port);
    }

    /**
     * Returns the op id for the running index build on the provided 'collectionName' and
     * 'indexName', or any index build if either is undefined. Returns -1 if there is no current
     * index build.
     * Accepts optional filter that can be used to customize the db.currentOp() query.
     *
     * @param {DB} database
     * @param {string} [collectionName]
     * @param {string} [indexName]
     * @param {Object} [filter]
     * @returns {number} opId
     */
    static getIndexBuildOpId(database, collectionName, indexName, filter) {
        let pipeline = [{$currentOp: {allUsers: true, idleConnections: true}}];
        if (filter) {
            pipeline.push({$match: filter});
        }
        const result = database
            .getSiblingDB("admin")
            .aggregate(pipeline, {readConcern: {level: "local"}})
            .toArray();
        let indexBuildOpId = -1;
        let indexBuildObj = {};
        let indexBuildNamespace = "";

        result.forEach(function (op) {
            if (op.op != "command") {
                return;
            }
            const cmdBody = op.command;

            if (cmdBody.createIndexes === undefined) {
                return;
            }
            // If no collection is provided, return any index build.
            if (
                !collectionName ||
                (cmdBody.createIndexes === collectionName &&
                    getCollectionNameFromFullNamespace(op.ns) === collectionName)
            ) {
                cmdBody.indexes.forEach((index) => {
                    if (!indexName || index.name === indexName) {
                        indexBuildOpId = op.opid;
                        indexBuildObj = index;
                        indexBuildNamespace = op.ns;
                    }
                });
            }
        });
        if (indexBuildOpId != -1) {
            jsTestLog(
                "found in progress index build: " +
                    tojson(indexBuildObj) +
                    " on namespace " +
                    indexBuildNamespace +
                    " opid: " +
                    indexBuildOpId,
            );
        }
        return indexBuildOpId;
    }

    /**
     * Wait for index build to start and return its op id.
     * Accepts optional filter that can be used to customize the db.currentOp() query.
     * The filter may be necessary in situations when the index build is delegated to a thread pool
     * managed by the IndexBuildsCoordinator and it is necessary to differentiate between the
     * client connection thread and the IndexBuildsCoordinator thread actively building the index.
     *
     * This does not ensure that the startIndexBuild oplog entry has been persisted durably.
     * @see IndexBuildTest.assertIndexesStartedDurableSoon
     *
     * @param {DB} database
     * @param {string} [collectionName]
     * @param {string} [indexName]
     * @param {Object} [filter]
     * @returns {number} opId
     */
    static waitForIndexBuildToStart(database, collectionName, indexName, filter) {
        if (collectionName) {
            collectionName = getTargetCollForIndexBuilds(
                database.getCollection(collectionName),
            ).getName();
        }

        let opId;
        assert.soon(function () {
            return (
                (opId = IndexBuildTest.getIndexBuildOpId(
                    database,
                    collectionName,
                    indexName,
                    filter,
                )) !== -1
            );
        }, "Index build operation not found after starting via parallelShell");
        return opId;
    }

    /**
     * Wait for index build to begin its collection scan phase and return its op id.
     * @param {DB} database
     * @param {string} [collectionName]
     * @param {string} [indexName]
     * @returns {number} opId
     */
    static waitForIndexBuildToScanCollection(database, collectionName, indexName) {
        // The collection scan is the only phase of an index build that uses a progress meter.
        // Since the progress meter can be detected in the db.currentOp() output, we will use this
        // information to determine when we are scanning the collection during the index build.
        const filter = {
            progress: {$exists: true},
        };
        return IndexBuildTest.waitForIndexBuildToStart(database, collectionName, indexName, filter);
    }

    /**
     * Wait for index build to stop.
     * @param {DB} database
     * @param {string} [collectionName]
     * @param {string} [indexName]
     */
    static waitForIndexBuildToStop(database, collectionName, indexName) {
        assert.soon(function () {
            return IndexBuildTest.getIndexBuildOpId(database, collectionName, indexName) === -1;
        }, "Index build operations still running after unblocking or killOp");
    }

    /**
     * Checks the db.currentOp() output for the index build with opId.
     *
     * An optional 'onOperationFn' callback accepts an operation to perform any additional checks.
     * @param {DB} database
     * @param {number} opId
     * @param {Function(Object)} [onOperationFn]
     */
    static assertIndexBuildCurrentOpContents(database, opId, onOperationFn) {
        const inprog = database.currentOp({opid: opId, "$all": true}).inprog;
        assert.eq(
            1,
            inprog.length,
            "unable to find opid " +
                opId +
                " in currentOp() result: " +
                tojson(database.currentOp()),
        );
        const op = inprog[0];
        assert.eq(opId, op.opid, "db.currentOp() returned wrong index build info: " + tojson(op));
        if (onOperationFn) {
            onOperationFn(op);
        }
    }

    /**
     * Returns true if `listIndexes` returns the '_id_' index for the collection
     * @param {DBCollection} coll
     * @returns {boolean}
     */
    static listIndexesIncludesId(coll) {
        const res = assert.commandWorked(coll.getDB().runCommand({listIndexes: coll.getName()}));
        return 1 == res.cursor.firstBatch.filter((i) => i.name == "_id_" || i.clustered).length;
    }

    /**
     * Helper for assertIndexes that automatically includes the '_id_' index for the collection as
     * needed.
     *
     * @param {DBCollection} coll
     * @param {number} numIndexes
     * @param {string[]} readyIndexes
     * @param {string[]} [notReadyIndexes]
     * @param {Object} [options]
     * @returns {Object} a map of index specs keyed by name
     */
    static assertIndexesIdHelper(coll, numIndexes, readyIndexes, notReadyIndexes, options) {
        if (IndexBuildTest.listIndexesIncludesId(coll)) {
            numIndexes++;
            readyIndexes.concat("_id_");
        }

        return IndexBuildTest.assertIndexes(
            coll,
            numIndexes,
            readyIndexes,
            notReadyIndexes,
            options,
        );
    }

    /**
     * Runs listIndexes command on collection.
     * If 'options' is provided, these will be sent along with the command request.
     * Asserts that all the indexes on this collection fit within the first batch of results.
     *
     * Does not guarantee that ready indexes have been durably checkpointed.
     * @see IndexBuildTest.assertIndexesDurable
     *
     * @param {DBCollection} coll
     * @param {number} numIndexes
     * @param {string[]} readyIndexes
     * @param {string[]} [notReadyIndexes]
     * @param {Object} [options]
     * @returns {Object} a map of index specs keyed by name
     */
    static assertIndexes(coll, numIndexes, readyIndexes, notReadyIndexes, options) {
        notReadyIndexes = notReadyIndexes || [];
        options = options || {};

        let res = assert.commandWorked(coll.runCommand("listIndexes", options));
        assert.eq(
            numIndexes,
            res.cursor.firstBatch.length,
            "unexpected number of indexes in collection: " + tojson(res),
        );

        // First batch contains all the indexes in the collection.
        assert.eq(0, res.cursor.id);

        // A map of index specs keyed by index name.
        const indexMap = res.cursor.firstBatch.reduce((m, spec) => {
            if (spec.hasOwnProperty("buildUUID")) {
                m[spec.spec.name] = spec;
            } else if (options.includeIndexBuildInfo) {
                m[spec.spec.name] = spec;
            } else {
                m[spec.name] = spec;
            }
            return m;
        }, {});

        // Check ready indexes.
        for (let name of readyIndexes) {
            assert(
                indexMap.hasOwnProperty(name),
                "ready index " + name + " missing from listIndexes result: " + tojson(indexMap),
            );
            const spec = indexMap[name];
            assert(
                !spec.hasOwnProperty("buildUUID"),
                "unexpected buildUUID field in " + name + " index spec: " + tojson(spec),
            );
            assert(
                !spec.hasOwnProperty("indexBuildInfo"),
                "unexpected indexBuildInfo field in " + name + " index spec: " + tojson(spec),
            );
        }

        // Check indexes that are not ready.
        for (let name of notReadyIndexes) {
            assert(
                indexMap.hasOwnProperty(name),
                "not-ready index " + name + " missing from listIndexes result: " + tojson(indexMap),
            );

            const spec = indexMap[name];
            if (options.includeBuildUUIDs) {
                assert(
                    spec.hasOwnProperty("spec"),
                    "expected spec field in " + name + ": " + tojson(spec),
                );
                assert(
                    spec.hasOwnProperty("buildUUID"),
                    "expected buildUUID field in " + name + ": " + tojson(spec),
                );
            } else if (options.includeIndexBuildInfo) {
                assert(
                    spec.hasOwnProperty("spec"),
                    "expected spec field in " + name + ": " + tojson(spec),
                );
                assert(
                    spec.hasOwnProperty("indexBuildInfo"),
                    "expected indexBuildInfo field in " + name + ": " + tojson(spec),
                );
                assert(
                    spec.indexBuildInfo.hasOwnProperty("buildUUID"),
                    "expected indexBuildInfo.buildUUID field in " + name + ": " + tojson(spec),
                );
            } else {
                assert(
                    !spec.hasOwnProperty("buildUUID"),
                    "unexpected buildUUID field in " + name + " index spec: " + tojson(spec),
                );
            }
        }

        return indexMap;
    }

    /**
     * Helper for assertIndexes ensures the given indexes are ready soon.
     *
     * Does not guarantee that ready indexes have been durably checkpointed.
     * @see IndexBuildTest.assertIndexesDurableSoon
     *
     * @param {DBCollection} coll
     * @param {number} numIndexes
     * @param {string[]} readyIndexes
     * @param {string[]} [notReadyIndexes]
     * @param {Object} [options]
     * @returns {Object} a map of index specs keyed by name
     */
    static assertIndexesSoon(coll, numIndexes, readyIndexes, notReadyIndexes, options) {
        let indexMap;
        assert.soonNoExcept(function () {
            indexMap = IndexBuildTest.assertIndexes(
                coll,
                numIndexes,
                readyIndexes,
                notReadyIndexes,
                options,
            );
            return true;
        });
        return indexMap;
    }

    /**
     * Asserts that the indexes with the given names (and/or buildUUIDs) have written oplog
     * entries of the given type. When using a persistent storage engine (i.e. WT), this
     * implies durability as the oplog is journaled.
     *
     * @param {string} oplogEntryType ("startIndexBuild", "commitIndexBuild", "abortIndexBuild")
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {UUID[]} [buildUUIDs]
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexOplogEntry(oplogEntryType, coll, indexes, buildUUIDs, queryOptions) {
        const conn = coll.getMongo();
        indexes = Array.isArray(indexes) ? indexes : [indexes];
        buildUUIDs ??= [];

        if (coll.getMetadata().type === "timeseries") {
            coll = getTargetCollForIndexBuilds(coll);
        }

        const assertOplogTimestamp = (query, msg) => {
            const res = conn
                .getDB("local")
                .getCollection("oplog.rs")
                .find(query)
                .sort({$natural: -1})
                .limit(1)
                .toArray();
            assert(
                res && Array.isArray(res) && res.length == 1 && res[0].hasOwnProperty("ts"),
                msg,
            );
            return res[0].ts;
        };

        let greatestOplogEntryDurable = Timestamp();
        const field = "o." + oplogEntryType;
        const baseQuery = {
            op: "c",
            ns: coll.getDB().getName() + ".$cmd",
            ...queryOptions,
        };
        baseQuery[field] = coll.getName();

        const timestamps = [];
        for (let indexName of indexes) {
            const nameQuery = {...baseQuery, "o.indexes": {$elemMatch: {name: indexName}}};
            const ts = assertOplogTimestamp(
                nameQuery,
                `${oplogEntryType} for index "${indexName}" not found`,
            );
            timestamps.push(ts);
        }
        for (let buildUUID of buildUUIDs) {
            const buildUUIDQuery = {...baseQuery, "o.indexBuildUUID": buildUUID};
            const ts = assertOplogTimestamp(
                buildUUIDQuery,
                `${oplogEntryType} for indexBuildUUID ${buildUUID} not found`,
            );
            timestamps.push(ts);
        }
        for (const oplogEntryDurable of timestamps) {
            if (timestampCmp(oplogEntryDurable, greatestOplogEntryDurable) > 0) {
                greatestOplogEntryDurable = oplogEntryDurable;
            }
        }
        return greatestOplogEntryDurable;
    }

    /**
     * Asserts that the indexes with the given names have written their startIndexBuild oplog
     * entries. When using a persistent storage engine (i.e. WT), this implies durability as the
     * oplog is journaled.
     *
     * This differs from {@link IndexBuildTest.waitForIndexBuildToStart} as it checks for the
     * presence of the startIndexBuild oplog entry rather than db.currentOp().
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesStarted(coll, indexes, queryOptions) {
        return IndexBuildTest.assertIndexOplogEntry(
            "startIndexBuild",
            coll,
            indexes,
            [],
            queryOptions,
        );
    }

    /**
     * Helper that ensures startIndexBuild oplog entries are written soon.
     * @see IndexBuildTest.assertIndexesStarted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesStartedSoon(coll, indexes, queryOptions) {
        let mostRecentTs;
        assert.soonNoExcept(() => {
            mostRecentTs = IndexBuildTest.assertIndexesStarted(coll, indexes, queryOptions);
            return true;
        });
        return mostRecentTs;
    }

    /**
     * Asserts that the indexes with the given names all have written their startIndexBuild oplog
     * entries and that those oplog entries have been durably persisted in a stable checkpoint.
     * @see IndexBuildTest.assertIndexesStarted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesStartedDurable(coll, indexes, queryOptions) {
        const conn = coll.getMongo();
        const mostRecentTs = IndexBuildTest.assertIndexesStarted(coll, indexes, queryOptions);
        const stableTs = assert.commandWorked(
            conn.adminCommand({replSetGetStatus: 1}),
        ).lastStableRecoveryTimestamp;
        assert.gte(
            timestampCmp(stableTs, mostRecentTs),
            0,
            `lastStableRecoveryTimestamp ${tojson(stableTs)} not caught up with latest oplog entry timestamp ${tojson(mostRecentTs)}`,
        );
        return mostRecentTs;
    }

    /**
     * Helper that ensures startIndexBuild oplog entries are durable in a stable checkpoint soon.
     * @see IndexBuildTest.assertIndexesStarted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesStartedDurableSoon(coll, indexes, queryOptions) {
        let mostRecentTs;
        assert.soonNoExcept(() => {
            const conn = coll.getMongo();
            mostRecentTs = IndexBuildTest.assertIndexesStarted(coll, indexes, queryOptions);
            const stableTs = assert.commandWorked(
                conn.adminCommand({replSetGetStatus: 1}),
            ).lastStableRecoveryTimestamp;
            return timestampCmp(stableTs, mostRecentTs) >= 0;
        }, "lastStableRecoveryTimestamp not caught up with latest oplog entry timestamp");
        return mostRecentTs;
    }

    /**
     * Asserts that the indexes with the given names (and/or buildUUIDs) have written their
     * commitIndexBuild oplog entries. When using a persistent storage engine (i.e. WT), this
     * implies durability as the oplog is journaled.
     *
     * This differs somewhat from {@link IndexBuildTest.assertIndexes} as it checks for the
     * presence of the commitIndexBuild oplog entry rather than the index metadata in the catalog.
     *
     * Returns the timestamp of the most recent commitIndexBuild oplog entry.
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {UUID[]} [buildUUIDs]
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesCommitted(coll, indexes, buildUUIDs, queryOptions) {
        return IndexBuildTest.assertIndexOplogEntry(
            "commitIndexBuild",
            coll,
            indexes,
            buildUUIDs,
            queryOptions,
        );
    }

    /**
     * Helper that ensures commitIndexBuild oplog entries are written soon.
     * @see IndexBuildTest.assertIndexesCommitted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {UUID[]} [buildUUIDs]
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesCommittedSoon(coll, indexes, buildUUIDs, queryOptions) {
        let greatestIndexCommitDurable;
        assert.soonNoExcept(() => {
            greatestIndexCommitDurable = IndexBuildTest.assertIndexesCommitted(
                coll,
                indexes,
                buildUUIDs,
                queryOptions,
            );
            return true;
        });
        return greatestIndexCommitDurable;
    }

    /**
     * Asserts that the indexes with the given names (and/or buildUUIDs) all have written their
     * commitIndexBuild oplog entries and that those oplog entries have been durably persisted in
     * a stable checkpoint. This implies stable checkpoint durability of the index itself.
     * @see IndexBuildTest.assertIndexesCommitted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {UUID[]} [buildUUIDs]
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesDurable(coll, indexes, buildUUIDs, queryOptions) {
        const conn = coll.getMongo();
        const greatestIndexCommitDurable = IndexBuildTest.assertIndexesCommitted(
            coll,
            indexes,
            buildUUIDs,
            queryOptions,
        );
        const stableTs = assert.commandWorked(
            conn.adminCommand({replSetGetStatus: 1}),
        ).lastStableRecoveryTimestamp;
        assert.gte(
            timestampCmp(stableTs, greatestIndexCommitDurable),
            0,
            `lastStableRecoveryTimestamp ${tojson(stableTs)} not caught up with latest commitIndexBuild timestamp ${tojson(greatestIndexCommitDurable)}`,
        );
        return greatestIndexCommitDurable;
    }

    /**
     * Asserts that the indexes with the given names (and/or buildUUIDs) all have written their
     * commitIndexBuild oplog entries and that those oplog entries have been durably persisted in
     * a stable checkpoint. This implies stable checkpoint durability of the index itself.
     * @see IndexBuildTest.assertIndexesCommitted
     *
     * @param {DBCollection} coll
     * @param {string|string[]} indexes
     * @param {UUID[]} [buildUUIDs]
     * @param {Object} [queryOptions]
     * @returns {Timestamp} timestamp of the most recent oplog entry
     */
    static assertIndexesDurableSoon(coll, indexes, buildUUIDs, queryOptions) {
        let greatestIndexCommitDurable;
        assert.soonNoExcept(() => {
            const conn = coll.getMongo();
            greatestIndexCommitDurable = IndexBuildTest.assertIndexesCommitted(
                coll,
                indexes,
                buildUUIDs,
                queryOptions,
            );
            const stableTs = assert.commandWorked(
                conn.adminCommand({replSetGetStatus: 1}),
            ).lastStableRecoveryTimestamp;
            return timestampCmp(stableTs, greatestIndexCommitDurable) >= 0;
        }, "lastStableRecoveryTimestamp not caught up with latest commitIndexBuild timestamp");
        return greatestIndexCommitDurable;
    }

    /**
     * Prevent subsequent index builds from running to completion.
     * @param {Mongo} conn
     */
    static pauseIndexBuilds(conn) {
        assert.commandWorked(
            conn.adminCommand({
                configureFailPoint: "hangAfterStartingIndexBuild",
                mode: "alwaysOn",
            }),
        );
    }

    /**
     * Unblock current and subsequent index builds.
     * @param {Mongo} conn
     */
    static resumeIndexBuilds(conn) {
        assert.commandWorked(
            conn.adminCommand({configureFailPoint: "hangAfterStartingIndexBuild", mode: "off"}),
        );
    }

    /**
     * Returns this node's index build attempt count document for the build, or null.
     * @param {Mongo} conn
     * @param {string} buildUUID
     */
    static findIndexBuildAttempts(conn, buildUUID) {
        return conn
            .getDB("local")
            .getCollection("system.indexBuilds")
            .findOne({_id: UUID(buildUUID)});
    }

    /**
     * Waits for the node to remove the index build's attempt count.
     * @param {Mongo} conn
     * @param {string} buildUUID
     */
    static assertIndexBuildAttemptsRemovedSoon(conn, buildUUID) {
        assert.soon(() => IndexBuildTest.findIndexBuildAttempts(conn, buildUUID) === null);
    }

    /**
     * Restarts the node in standalone mode to build the index in a rolling fashion.
     *
     * @param {ReplSetTest} rst
     * @param {Mongo} node
     * @param {number} port the port for the standalone to listen on
     * @param {string} dbName
     * @param {string} collName
     * @param {Object} indexSpec
     * @param {string} indexName
     */
    static buildIndexOnNodeAsStandalone(rst, node, port, dbName, collName, indexSpec, indexName) {
        jsTestLog("Restarting as standalone: " + node.host);
        rst.stop(node, /*signal=*/ null, /*opts=*/ null, {forRestart: true, waitpid: true});
        const standalone = MongoRunner.runMongod({
            restart: true,
            dbpath: node.dbpath,
            port: port,
            setParameter: {
                disableLogicalSessionCacheRefresh: true,
                ttlMonitorEnabled: false,
            },
        });

        jsTestLog("Building index on standalone: " + standalone.host);
        const standaloneDB = standalone.getDB(dbName);
        const standaloneColl = standaloneDB.getCollection(collName);
        assert.commandWorked(standaloneColl.createIndex(indexSpec, {name: indexName}));

        jsTestLog("Restarting as replica set node: " + node.host);
        MongoRunner.stopMongod(standalone);
        rst.restart(node);
        rst.awaitReplication();
    }

    /**
     * This function checks that the given logID has been emitted for the buildUUID of each
     * index in indexesToCheck (or notReadyIndexes, if the former is not provided).
     *
     * @param {DBCollection} coll
     * @param {number} logID
     * @param {string[]} readyIndexes
     * @param {string[]} notReadyIndexes
     * @param {string[]} [indexesToCheck=notReadyIndexes]
     * @returns {Object} indexMap
     */
    static checkLogByBuildUUIDForIndexes(
        coll,
        logID,
        readyIndexes,
        notReadyIndexes,
        indexesToCheck,
    ) {
        indexesToCheck ??= notReadyIndexes;

        const indexMap = IndexBuildTest.assertIndexesIdHelper(
            coll,
            readyIndexes.length + notReadyIndexes.length,
            readyIndexes,
            notReadyIndexes,
            {includeBuildUUIDs: true},
        );

        const extractedBuildUUIDs = {};
        for (let indexName of indexesToCheck) {
            let extractedBuildUUID = extractUUIDFromObject(indexMap[indexName].buildUUID);
            extractedBuildUUIDs[extractedBuildUUID] = true;
        }

        for (let extractedBuildUUID in extractedBuildUUIDs) {
            jsTest.log(`Checking for logID ${logID} for index build ${extractedBuildUUID}`);
            checkLog.containsJson(coll.getMongo(), logID, {
                buildUUID: function (uuid) {
                    return uuid && uuid["uuid"]["$uuid"] === extractedBuildUUID;
                },
            });
        }

        return indexMap;
    }
};

/**
 * The resumable index build tests scan the restarted node's in-memory log for specific log IDs
 * emitted while the build resumes. The log only retains the most recent `ramLogMaxLines` lines, so
 * the lines the test is looking for can be evicted before it gets to them. Thus, we set
 * `ramLogMaxLines` to a high value.
 */
export const kRamLogMaxLines = 4096;

export const ResumableIndexBuildTest = class {
    /**
     * Returns the OTel file exporter options for resumable index build tests: the metrics
     * directory and the setParameter fields that point a node at it. Without OTel, returns an
     * empty setParameter. Exports are slowed so each node's JSONL stays under the shell cat()
     * 16 MiB cap on long-running variants (e.g. TSAN); readers only need the latest snapshot.
     */
    static otelOptions(testName = jsTestName()) {
        if (!buildSupportsOtel()) return {setParameter: {}};
        const {metricsDir, otelParams} = otelFileExportParams(testName);
        return {metricsDir, setParameter: {...otelParams, openTelemetryExportIntervalMillis: 5000}};
    }

    // Rollback fixtures share a metrics directory among all nodes. Each read looks up the PID of
    // the process currently behind conn, so the reader follows conn across restarts.
    static resumeMetricsReader(conn) {
        if (!buildSupportsOtel()) return null;
        const {openTelemetryMetricsDirectory} = assert.commandWorked(
            conn.adminCommand({getParameter: 1, openTelemetryMetricsDirectory: 1}),
        );
        assert(openTelemetryMetricsDirectory, "Missing resume metrics directory");
        return () => {
            const pid = Number(assert.commandWorked(conn.getDB("admin").serverStatus()).pid);
            return readResumeMetrics(openTelemetryMetricsDirectory, pid).started;
        };
    }

    /**
     * Returns a version of the given array that has been flattened into one dimension.
     */
    static flatten(array) {
        return array.reduce((accumulator, element) => accumulator.concat(element), []);
    }

    /**
     * Generates index names based on the shape of 'indexSpecs'.
     */
    static generateIndexNames(indexSpecs) {
        const indexNames = new Array(indexSpecs.length);
        for (let i = 0; i < indexSpecs.length; i++) {
            indexNames[i] = new Array(indexSpecs[i].length);
            for (let j = 0; j < indexSpecs[i].length; j++) {
                indexNames[i][j] = "resumable_index_build_" + i + "_" + j;
            }
        }
        return indexNames;
    }

    /**
     * Generates the fail point data and appends it to the 'data' field of each element in
     * 'failPoints'. Returns the build UUIDs of the index builds on the given collection.
     */
    static generateFailPointsData(coll, failPoints, failPointsIteration, indexNames) {
        const indexNamesFlat = ResumableIndexBuildTest.flatten(indexNames);
        const indexNamesFlatSinglePerBuild = new Array(indexNames.length);
        const buildUUIDs = new Array(indexNames.length);
        for (let i = 0; i < indexNames.length; i++) {
            indexNamesFlatSinglePerBuild[i] = indexNames[i][0];
            buildUUIDs[i] = extractUUIDFromObject(
                IndexBuildTest.assertIndexesIdHelper(
                    coll,
                    indexNamesFlat.length,
                    [],
                    indexNamesFlat,
                    {
                        includeBuildUUIDs: true,
                    },
                )[indexNames[i][0]].buildUUID,
            );
        }

        // If there is only one failpoint, its data must include all build UUIDs and index names.
        // Otherwise, each failpoint should only have its respective build UUID and index name(s).
        for (let i = 0; i < failPoints.length; i++) {
            const data = {
                buildUUIDs: failPoints.length === 1 ? buildUUIDs : [buildUUIDs[i]],
                indexNames:
                    failPoints.length === 1 ? indexNamesFlatSinglePerBuild : [indexNames[i][0]],
                iteration: failPointsIteration,
            };
            if (failPoints[i].data) {
                failPoints[i].data.buildUUIDs = failPoints[i].data.buildUUIDs.concat(
                    data.buildUUIDs,
                );
                failPoints[i].data.indexNames = failPoints[i].data.indexNames.concat(
                    data.indexNames,
                );
            } else {
                failPoints[i].data = data;
            }
        }

        return buildUUIDs;
    }

    /**
     * Disables the fail points specified by 'failPointsToDisable' and then waits for the fail
     * points specified by 'failPoints' to be reached.
     */
    static waitForFailPoints(conn, failPointsToDisable, failPoints, failPointForSingleIndexBuild) {
        assert.commandWorked(conn.adminCommand({clearLog: "global"}));
        for (const fp of failPointsToDisable) {
            assert.commandWorked(conn.adminCommand({configureFailPoint: fp, mode: "off"}));
        }

        // Wait for the index builds to reach their respective failpoints.
        for (const failPoint of failPoints) {
            if (failPoint.logIdWithBuildUUID) {
                for (const buildUUID of failPoint.data.buildUUIDs) {
                    checkLog.containsJson(conn, failPoint.logIdWithBuildUUID, {
                        buildUUID: function (uuid) {
                            return uuid && uuid["uuid"]["$uuid"] === buildUUID;
                        },
                    });
                }
            } else if (failPoint.logIdWithIndexName) {
                for (const indexName of failPoint.data.indexNames) {
                    checkLog.containsJson(conn, failPoint.logIdWithIndexName, {index: indexName});
                }
            } else if (failPoint.useWaitForFailPointForSingleIndexBuild) {
                assert.eq(
                    failPoints.length,
                    1,
                    "Can only use useWaitForFailPointForSingleIndexBuild with a single index build",
                );
                failPointForSingleIndexBuild.wait();
            } else {
                assert(
                    false,
                    "Must specify one of logIdWithBuildUUID, logIdWithIndexName, and " +
                        "useWaitForFailPointForSingleIndexBuild",
                );
            }
        }
    }

    /**
     * Runs the createIndexes command with the given index specs and corresponding index names and
     * expects it to fail with InterruptedDueToReplStateChange.
     */
    static createIndexesFails(db, collName, indexSpecs, indexNames) {
        const indexes = new Array(indexSpecs.length);
        for (let i = 0; i < indexSpecs.length; i++) {
            indexes[i] = {key: indexSpecs[i], name: indexNames[i]};
        }

        assert.commandFailedWithCode(
            db.runCommand({createIndexes: collName, indexes: indexes}),
            ErrorCodes.InterruptedDueToReplStateChange,
        );
    }

    /**
     * Runs createIndexFn in a parallel shell to create indexes, modifying the collection with the
     * side writes table.
     *
     * 'createIndexFn' should take three parameters: collection name, index specifications, and
     *   index names.
     *
     * 'indexNames' should follow the exact same format as 'indexSpecs'. For example, if indexSpecs
     *   is [[{a: 1}, {b: 1}], [{c: 1}]], a valid indexNames would look like
     *   [["index_1", "index_2"], ["index_3"]].
     *
     * 'sideWrites' can be an array specifying documents to be inserted into the side writes table,
     * or a function that performs any series of operations (inserts, deletes, or updates) with the
     * side writes table
     *
     * If {hangBeforeBuildingIndex: true}, returns with the hangBeforeBuildingIndex failpoint
     * enabled and the index builds hanging at this point.
     */
    static createIndexesWithSideWrites(
        test,
        createIndexesFn,
        coll,
        indexSpecs,
        indexNames,
        sideWrites,
        {hangBeforeBuildingIndex} = {
            hangBeforeBuildingIndex: false,
        },
    ) {
        const primary = test.getPrimary();
        const fp = configureFailPoint(primary, "hangBeforeBuildingIndex");

        const awaitCreateIndexes = new Array(indexSpecs.length);
        for (let i = 0; i < indexSpecs.length; i++) {
            awaitCreateIndexes[i] = startParallelShell(
                funWithArgs(createIndexesFn, coll.getName(), indexSpecs[i], indexNames[i]),
                primary.port,
            );
        }

        // Wait for the index builds to be registered so that they can be recognized using their
        // build UUIDs.
        const indexNamesFlat = ResumableIndexBuildTest.flatten(indexNames);
        let indexes;
        assert.soonNoExcept(function () {
            indexes = IndexBuildTest.assertIndexesIdHelper(
                coll,
                indexNamesFlat.length,
                [],
                indexNamesFlat,
                {
                    includeBuildUUIDs: true,
                },
            );

            return true;
        });

        // Wait for the index builds to reach the hangBeforeBuildingIndex failpoint.
        for (const indexName of indexNamesFlat) {
            checkLog.containsJson(primary, [4940900, 10978300], {
                buildUUID: function (uuid) {
                    return (
                        uuid &&
                        uuid["uuid"]["$uuid"] ===
                            extractUUIDFromObject(indexes[indexName].buildUUID)
                    );
                },
            });
        }

        if (Array.isArray(sideWrites)) {
            assert.commandWorked(coll.insert(sideWrites));
        } else {
            sideWrites(coll);
        }

        // Before building the index, wait for the the last op to be committed so that establishing
        // the majority read cursor does not race with step down.
        test.awaitLastOpCommitted();

        if (!hangBeforeBuildingIndex) fp.off();

        return awaitCreateIndexes;
    }

    /**
     * The same as createIndexesWithSideWrites() above, specialized for the case of a single index
     * to build.
     */
    static createIndexWithSideWrites(
        test,
        createIndexesFn,
        coll,
        indexSpec,
        indexName,
        sideWrites,
        {hangBeforeBuildingIndex} = {hangBeforeBuildingIndex: false},
    ) {
        return ResumableIndexBuildTest.createIndexesWithSideWrites(
            test,
            createIndexesFn,
            coll,
            [indexSpec],
            [indexName],
            sideWrites,
            {
                hangBeforeBuildingIndex: hangBeforeBuildingIndex,
            },
        )[0];
    }

    /**
     * Asserts that the specified index builds completed successfully.
     */
    static assertCompleted(conn, coll, buildUUIDs, indexNames) {
        for (const buildUUID of buildUUIDs) {
            checkLog.containsJson(conn, 20663, {
                buildUUID: function (uuid) {
                    return uuid && uuid["uuid"]["$uuid"] === buildUUID;
                },
                namespace: getTargetCollForIndexBuilds(coll).getFullName(),
            });
        }
        IndexBuildTest.assertIndexesIdHelper(coll, indexNames.length, indexNames);
    }

    /**
     * Restarts the given node, ensuring that the index builds write their state to disk upon
     * shutdown and are completed upon startup. Returns the build UUIDs of the index builds that
     * were resumed.
     */
    static restartWithUpgrade(
        rst,
        upg,
        conn,
        coll,
        indexNames,
        failPoints,
        failPointsIteration,
        shouldComplete = true,
        failPointAfterStartup,
        runBeforeStartup,
        options,
    ) {
        clearRawMongoProgramOutput();

        const buildUUIDs = ResumableIndexBuildTest.generateFailPointsData(
            coll,
            failPoints,
            failPointsIteration,
            indexNames,
        );

        // Don't interrupt the index builds for shutdown until they are at the desired point.
        const shutdownFpTimesEntered = configureFailPoint(conn, "hangBeforeShutdown").timesEntered;

        const awaitContinueShutdown = startParallelShell(
            funWithArgs(
                async function (failPoints, shutdownFpTimesEntered) {
                    const {ResumableIndexBuildTest} = await import(
                        "jstests/noPassthrough/libs/index_builds/index_build.js"
                    );
                    const {configureFailPoint, kDefaultWaitForFailPointTimeout} = await import(
                        "jstests/libs/fail_point_util.js"
                    );

                    // Wait until we hang before shutdown to ensure that we do not move the index builds
                    // forward before the step down process is complete.
                    assert.commandWorked(
                        db.adminCommand({
                            waitForFailPoint: "hangBeforeShutdown",
                            timesEntered: shutdownFpTimesEntered + 1,
                            maxTimeMS: kDefaultWaitForFailPointTimeout,
                        }),
                    );

                    // Move the index builds forward to the points that we want them to be interrupted
                    // for shutdown at.
                    let failPointForSingleIndexBuild;
                    for (const failPoint of failPoints) {
                        failPointForSingleIndexBuild = configureFailPoint(
                            db.getMongo(),
                            failPoint.name,
                            failPoint.data,
                        );
                    }

                    ResumableIndexBuildTest.waitForFailPoints(
                        db.getMongo(),
                        ["hangBeforeBuildingIndex"],
                        failPoints,
                        failPointForSingleIndexBuild,
                    );

                    // Disabling this failpoint will allow shutdown to continue and cause the operation
                    // context to be killed. This will cause the failpoint specified by failPointName
                    // to be interrupted and allow the index builds to be interrupted for shutdown at
                    // their current locations.
                    assert.commandWorked(
                        db.adminCommand({configureFailPoint: "hangBeforeShutdown", mode: "off"}),
                    );
                },
                failPoints,
                shutdownFpTimesEntered,
            ),
            conn.port,
        );

        rst.stop(conn);
        awaitContinueShutdown();

        // Ensure that the resumable index build state was written to disk upon clean shutdown.
        for (const buildUUID of buildUUIDs) {
            assert(RegExp("4841502.*" + buildUUID).test(rawMongoProgramOutput(".*")));
        }

        if (runBeforeStartup) runBeforeStartup();

        const setParameter = {
            logComponentVerbosity: tojson({index: 1, storage: 1}),
            ramLogMaxLines: kRamLogMaxLines,
        };
        if (failPointAfterStartup) {
            Object.extend(setParameter, {
                ["failpoint." + failPointAfterStartup]: tojson({mode: "alwaysOn"}),
            });
        }
        const startOptions = Object.assign({noCleanData: true}, options || {});
        startOptions.setParameter = Object.assign(setParameter, startOptions.setParameter || {});
        upg.start(conn, startOptions);
        reconnect(conn);
        upg.waitForMyState(conn, [ReplSetTest.State.PRIMARY, ReplSetTest.State.SECONDARY]);

        if (shouldComplete) {
            // Ensure that the index builds were completed upon the node starting back up.
            ResumableIndexBuildTest.assertCompleted(
                conn,
                coll,
                buildUUIDs,
                ResumableIndexBuildTest.flatten(indexNames),
            );
        }

        for (const fp of failPoints) {
            delete fp.data;
        }

        return buildUUIDs;
    }

    static restart(
        rst,
        conn,
        coll,
        indexNames,
        failPoints,
        failPointsIteration,
        shouldComplete = true,
        failPointAfterStartup,
        runBeforeStartup,
        options,
    ) {
        return ResumableIndexBuildTest.restartWithUpgrade(
            rst,
            rst,
            conn,
            coll,
            indexNames,
            failPoints,
            failPointsIteration,
            shouldComplete,
            failPointAfterStartup,
            runBeforeStartup,
            options,
        );
    }

    /**
     * Asserts that given indexes are ready on all nodes in the replica set, then calls checkIndexes to test
     * post-build inserts, perform validation, and ultimately drop the indexes.
     */
    static assertIndexesReadyAndValidate(
        test,
        dbName,
        collName,
        indexNames,
        postIndexBuildWrites,
        skipDropping = false,
    ) {
        var expectedIndexes = ["_id_"];
        for (const name of indexNames) {
            expectedIndexes.push(name);
        }

        test.awaitReplication();
        for (const node of test.nodes ? test.nodes : test.getTestFixture().nodes) {
            IndexBuildTest.assertIndexes(
                node.getDB(dbName).getCollection(collName),
                expectedIndexes.length,
                expectedIndexes,
            );
        }

        ResumableIndexBuildTest.checkIndexes(
            test,
            dbName,
            collName,
            indexNames,
            postIndexBuildWrites,
            skipDropping,
        );
    }

    /**
     * Makes sure that inserting into a collection outside of an index build works properly,
     * validates indexes on all nodes in the replica set, and drops the index at the end.
     */
    static checkIndexes(
        test,
        dbName,
        collName,
        indexNames,
        postIndexBuildWrites,
        skipDropping = false,
    ) {
        const primary = test.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);

        test.awaitReplication();

        if (Array.isArray(postIndexBuildWrites)) {
            assert.commandWorked(coll.insert(postIndexBuildWrites));
        } else {
            postIndexBuildWrites(coll);
        }

        for (const node of test.nodes ? test.nodes : test.getTestFixture().nodes) {
            const res = node.getDB(dbName).getCollection(collName).validate();
            assert(res.valid, "Index validation failed: " + tojson(res));
        }

        if (!skipDropping) {
            for (const names of indexNames) {
                assert.commandWorked(coll.dropIndexes(names));
            }
        }
    }

    static checkResume(
        conn,
        buildUUIDs,
        expectedResumePhases,
        resumeChecks,
        {before = {}, readMetrics = this.resumeMetricsReader(conn)} = {},
    ) {
        const expected = {...before};
        for (let i = 0; i < buildUUIDs.length; i++) {
            const phase = expectedResumePhases[expectedResumePhases.length === 1 ? 0 : i];
            const buildUUID = (uuid) => uuid && uuid.uuid.$uuid === buildUUIDs[i];
            // Ensure that the resume info contains the correct phase to resume from.
            if (readMetrics) {
                expected[phase] = (expected[phase] ?? 0) + 1;
            } else {
                // Older binaries and builds without OTel still need this log check.
                checkLog.containsJson(conn, 4841700, {
                    buildUUID,
                    details: (details) => details.phase === phase,
                });
            }

            const resumeCheck = resumeChecks[resumeChecks.length === 1 ? 0 : i];
            if (resumeCheck.numScannedAfterResume) {
                // Ensure that the resumed index build resumed the collection scan from the correct
                // location. The docsScanned metric is process-wide and cannot attribute a count to
                // one build when several resume, so keep this per-build log assertion.
                checkLog.containsJson(conn, 20391, {
                    buildUUID,
                    totalRecords: resumeCheck.numScannedAfterResume,
                });
            } else if (resumeCheck.skippedPhaseLogID) {
                // Ensure that the resumed index build does not perform a phase that it already
                // completed before being interrupted for shutdown.
                assert(
                    !checkLog.checkContainsOnceJson(conn, resumeCheck.skippedPhaseLogID, {
                        buildUUID,
                    }),
                    "Found log " +
                        resumeCheck.skippedPhaseLogID +
                        " for index build " +
                        buildUUIDs[i] +
                        " when this phase should not have run after resuming",
                );
            } else {
                assert(false, "Must specify one of numScannedAfterResume and skippedPhaseLogID");
            }
        }

        if (readMetrics) {
            // Exports are periodic and may capture only a subset of concurrent resume attempts.
            let observed;
            assert.soon(() => {
                observed = readMetrics();
                return Object.keys(expected).every((phase) => observed[phase] >= expected[phase]);
            }, `Waiting for ${RESUME_METRICS.started}`);
            assert.docEq(observed, expected, "Unexpected resume attempts by phase");
        }
    }

    /**
     * Runs a resumable index build test on the specified namespace, starting it on the 'rst'
     * replica set and resuming it in the 'upg' replica set, which could be a different binary
     * version.
     *
     * 'indexSpecs' is a 2d array that specifies all indexes that should be built. The first
     *   dimension indicates separate calls to the createIndexes command, while the second
     *   dimension is for indexes that are built together using one call to createIndexes.
     *
     * 'failPoints' is an array of objects that contain two fields: 'name', which specifies the
     *   name of the failpoint, and exactly one of 'logIdWithBuildUUID' and 'logIdWithIndexName'.
     *   The former is used for failpoints whose log message includes the build UUID, and the
     *   latter is used for failpoints whose log message includes the index name. The array must
     *   either contain one element, in which case that one element will be applied to all index
     *   builds specified above, or it must be exactly the length of 'indexSpecs'.
     *
     * 'failPointsIteration' is an integer value used as the 'iteration' field in the failpoint
     *   data for every failpoint specified above.
     *
     * 'expectedResumePhases' is an array of strings that specify the name of the phases that each
     *   index build is expected to resume in. The array must either contain one string, in which
     *   case all index builds will be expected to resume from that phase, or it must be exactly
     *   the length of 'indexSpecs'.
     *
     * 'resumeChecks' is an array of objects that contain exactly one of 'numScannedAfterResume' and
     *   'skippedPhaseLogID'. The former is used to verify that the index build scanned the
     *   expected number of documents in the collection scan after resuming. The latter is used for
     *   phases which do not perform a collection scan after resuming, to verify that the index
     *   build did not resume from an earlier phase than expected.
     *
     * 'sideWrites' is an array of documents inserted during the initialization phase so that they
     *   are inserted into the side writes table and processed during the drain writes phase.
     *
     * 'postIndexBuildInserts' is an array of documents inserted after the index builds have
     *   completed.
     */
    static runAndUpgrade(
        rst,
        upg,
        dbName,
        collName,
        indexSpecs,
        failPoints,
        failPointsIteration,
        expectedResumePhases,
        resumeChecks,
        sideWrites = [],
        postIndexBuildInserts = [],
        restartOptions,
    ) {
        const primary = rst.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);
        const indexNames = ResumableIndexBuildTest.generateIndexNames(indexSpecs);

        const awaitCreateIndexes = ResumableIndexBuildTest.createIndexesWithSideWrites(
            rst,
            async function (collName, indexSpecs, indexNames) {
                const {ResumableIndexBuildTest} = await import(
                    "jstests/noPassthrough/libs/index_builds/index_build.js"
                );
                ResumableIndexBuildTest.createIndexesFails(db, collName, indexSpecs, indexNames);
            },
            coll,
            indexSpecs,
            indexNames,
            sideWrites,
            {hangBeforeBuildingIndex: true},
        );

        // Only the binary that resumes the build needs to support the metric.
        const useMetrics =
            buildSupportsOtel() &&
            MongoRunner.compareBinVersions(restartOptions?.binVersion, "9.1.0") >= 0;
        if (useMetrics) {
            restartOptions = {
                ...restartOptions,
                setParameter: {
                    ...restartOptions?.setParameter,
                    ...ResumableIndexBuildTest.otelOptions().setParameter,
                },
            };
        }
        const buildUUIDs = ResumableIndexBuildTest.restartWithUpgrade(
            rst,
            upg,
            primary,
            coll,
            indexNames,
            failPoints,
            failPointsIteration,
            true,
            undefined,
            undefined,
            restartOptions,
        );

        for (const awaitCreateIndex of awaitCreateIndexes) {
            awaitCreateIndex();
        }

        ResumableIndexBuildTest.checkResume(
            primary,
            buildUUIDs,
            expectedResumePhases,
            resumeChecks,
            {readMetrics: useMetrics ? this.resumeMetricsReader(primary) : null},
        );

        ResumableIndexBuildTest.checkIndexes(
            rst,
            dbName,
            collName,
            indexNames,
            postIndexBuildInserts,
        );
    }

    /**
     *  Runs a resumable index build test on the specified namespace and replica set. See
     * `runAndUpgrade' for paremeters documentation.
     */
    static run(
        rst,
        dbName,
        collName,
        indexSpecs,
        failPoints,
        failPointsIteration,
        expectedResumePhases,
        resumeChecks,
        sideWrites = [],
        postIndexBuildInserts = [],
        restartOptions,
    ) {
        this.runAndUpgrade(
            rst,
            rst,
            dbName,
            collName,
            indexSpecs,
            failPoints,
            failPointsIteration,
            expectedResumePhases,
            resumeChecks,
            sideWrites,
            postIndexBuildInserts,
            restartOptions,
        );
    }

    /**
     * Runs the resumable index build test specified by the provided failpoint information and
     * index spec on the provided replica set and namespace. This will specifically be used to test
     * that resuming an index build on the former primary works. Documents specified by sideWrites
     * will be inserted during the initialization phase so that they are inserted into the side
     * writes table and processed during the drain writes phase.
     */
    static runOnPrimaryToTestCommitQuorum(
        rst,
        dbName,
        collName,
        indexSpec,
        resumeNodeFailPointName,
        otherNodeFailPointName,
        sideWrites = [],
        postIndexBuildInserts = [],
    ) {
        const resumeNode = rst.getPrimary();
        const resumeDB = resumeNode.getDB(dbName);
        const secondary = rst.getSecondary();
        const coll = resumeDB.getCollection(collName);
        const indexName = "resumable_index_build";

        const resumeNodeFp = configureFailPoint(resumeNode, resumeNodeFailPointName);
        const otherNodeFp = configureFailPoint(secondary, otherNodeFailPointName);

        const awaitCreateIndex = ResumableIndexBuildTest.createIndexWithSideWrites(
            rst,
            function (collName, indexSpec, indexName) {
                assert.commandFailedWithCode(
                    db.getCollection(collName).createIndex(indexSpec, {name: indexName}),
                    ErrorCodes.InterruptedDueToReplStateChange,
                );
            },
            coll,
            indexSpec,
            indexName,
            sideWrites,
        );

        otherNodeFp.wait();
        resumeNodeFp.wait();

        const buildUUID = extractUUIDFromObject(
            IndexBuildTest.assertIndexesIdHelper(coll, 1, [], [indexName], {
                includeBuildUUIDs: true,
            })[indexName].buildUUID,
        );

        clearRawMongoProgramOutput();
        rst.stop(resumeNode);
        assert(RegExp("4841502.*" + buildUUID).test(rawMongoProgramOutput(".*")));

        rst.start(resumeNode, {
            noCleanData: true,
            setParameter: {ramLogMaxLines: kRamLogMaxLines},
        });
        reconnect(resumeNode);
        rst.waitForMyState(resumeNode, [ReplSetTest.State.PRIMARY, ReplSetTest.State.SECONDARY]);
        otherNodeFp.off();

        // Ensure that the index build was completed upon the node starting back up.
        ResumableIndexBuildTest.assertCompleted(resumeNode, coll, [buildUUID], [indexName]);

        awaitCreateIndex();

        ResumableIndexBuildTest.checkIndexes(
            rst,
            dbName,
            collName,
            [indexName],
            postIndexBuildInserts,
        );
    }

    /**
     * Runs a test attempting to resume an index build after an unclean shutdown.
     * The test does by configuring the targeted crash node to hang at a particular index build
     * failpoint, starting the index build and concurrently inserting side writes,
     * killing/restarting the targeted node, and then validating that the index build resumed and
     * completed successfully.
     *
     * @param {ReplSetTest} rst
     * @param {string} dbName
     * @param {string} collName
     * @param {Object} indexSpec
     * @param {Mongo} nodeToCrash
     * @param {string} failpointToHang
     * @param {boolean} expectResume
     * @param {string} expectedResumePhase
     * @param {Object[] | Function} sideWrites
     * @param {Object[] | Function} postIndexBuildWrites
     */
    static runWithCrash(
        rst,
        dbName,
        collName,
        indexSpec,
        nodeToCrash,
        failpointToHang,
        expectResume,
        expectedResumePhase,
        sideWrites = [],
        postIndexBuildWrites = [],
    ) {
        const primary = rst.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);
        const indexName = "resumable_index_build";
        const hostType = nodeToCrash.host == primary.host ? "primary" : "secondary";

        const crashNodeFp = configureFailPoint(nodeToCrash, failpointToHang);
        jsTest.log.info(
            `configured failpoint ${failpointToHang} on node ${hostType} (${nodeToCrash.host})`,
        );

        jsTest.log.info("kicking off index build and side writes");
        const awaitCreateIndex = ResumableIndexBuildTest.createIndexWithSideWrites(
            rst,
            function (collName, indexSpec, indexName) {
                // If the secondary is shutdown for too long, the primary will step down until it
                // can reach the secondary again. In this case, the index build will continue in the
                // background.
                assert.commandWorkedOrFailedWithCode(
                    db.getCollection(collName).createIndex(indexSpec, {name: indexName}),
                    ErrorCodes.InterruptedDueToReplStateChange,
                );
            },
            coll,
            indexSpec,
            indexName,
            sideWrites,
        );

        crashNodeFp.wait();

        // Ensure that all nodes are ready to vote except the one designated to crash and hanging at the given failpoint.
        const buildUUID = IndexBuildTest.assertIndexesIdHelper(coll, 1, [], [indexName], {
            includeBuildUUIDs: true,
        })[indexName].buildUUID;
        const buildUUIDStr = extractUUIDFromObject(buildUUID);
        assert.soon(() => {
            const buildInfo = primary
                .getCollection("config.system.indexBuilds")
                .findOne({_id: buildUUID});
            if (!buildInfo || !buildInfo.commitReadyMembers) {
                return false;
            }

            for (const node of rst.nodes ? rst.nodes : rst.getTestFixture().nodes) {
                if (
                    node.host != nodeToCrash.host &&
                    !buildInfo.commitReadyMembers.includes(node.host)
                ) {
                    return false;
                }

                if (
                    node.host == nodeToCrash.host &&
                    buildInfo.commitReadyMembers.includes(node.host)
                ) {
                    return false;
                }
            }

            return true;
        });

        jsTest.log.info(
            `index build ${buildUUIDStr} ready to commit on all nodes except for ${hostType} (${nodeToCrash.host})`,
        );

        jsTest.log.info(
            `forcing checkpoint with fsync command on ${hostType} (${nodeToCrash.host})`,
        );
        nodeToCrash.adminCommand({fsync: 1});

        jsTest.log.info(`crashing ${hostType} (${nodeToCrash.host})`);
        rst.stop(
            nodeToCrash,
            /*signal*/ 9,
            /*opts*/ {allowedExitCode: MongoRunner.EXIT_SIGKILL},
            {forRestart: true},
        );

        jsTest.log.info(`restarting ${hostType} (${nodeToCrash.host})`);
        rst.start(
            nodeToCrash,
            {noCleanData: true, setParameter: {ramLogMaxLines: kRamLogMaxLines}},
            /*restart*/ true,
        );
        reconnect(nodeToCrash);

        // Ensure that we resume or restart the index build as expected after node crash/restart.
        const restartingLog = {type: "restart", logID: 20660};
        const resumingLog = {type: "resume", logID: 4841700};
        const checkLogAfterRestart = (
            tgtNode,
            monitoringFor,
            buildUUIDStr,
            expectedResumePhase,
        ) => {
            jsTest.log.info(
                `monitoring logs for ${monitoringFor.type} (${monitoringFor.logID}) of ${buildUUIDStr} in phase "${expectedResumePhase}"`,
            );
            let attrsDict = {};
            if (buildUUIDStr) {
                attrsDict.buildUUID = function (uuid) {
                    return uuid && uuid["uuid"]["$uuid"] === buildUUIDStr;
                };
            }
            if (expectedResumePhase && monitoringFor.type === "resume") {
                attrsDict.details = function (details) {
                    return details.phase === expectedResumePhase;
                };
            }
            checkLog.containsJson(
                tgtNode,
                monitoringFor.logID,
                attrsDict,
                /*timeoutMillis*/ 30 * 1000,
            );
        };
        let monitoredLog = expectResume ? resumingLog : restartingLog;
        checkLogAfterRestart(nodeToCrash, monitoredLog, buildUUIDStr, expectedResumePhase);

        jsTest.log.info("performing final index validation");
        awaitCreateIndex();
        ResumableIndexBuildTest.assertIndexesReadyAndValidate(
            rst,
            dbName,
            collName,
            [indexName],
            postIndexBuildWrites,
            /*skipDropping*/ true,
        );
    }

    /**
     * Runs the resumable index build test specified by the provided failpoint information and
     * index spec on the provided replica set and namespace. This will specifically be used to test
     * that resuming an index build on a secondary works. Documents specified by sideWrites will be
     * inserted during the initialization phase so that they are inserted into the side writes
     * table and processed during the drain writes phase.
     */
    static runOnSecondary(
        rst,
        dbName,
        collName,
        indexSpec,
        resumeNodeFailPointName,
        resumeNodeFailPointIteration,
        primaryFailPointName,
        sideWrites = [],
        postIndexBuildInserts = [],
    ) {
        const primary = rst.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);
        const indexName = "resumable_index_build";
        const resumeNode = rst.getSecondary();
        const resumeNodeColl = resumeNode.getDB(dbName).getCollection(collName);

        const resumeNodeFp = configureFailPoint(resumeNode, "hangBeforeBuildingIndex");

        let primaryFp;
        if (primaryFailPointName) {
            primaryFp = configureFailPoint(primary, primaryFailPointName);
        }

        const awaitCreateIndex = ResumableIndexBuildTest.createIndexWithSideWrites(
            rst,
            function (collName, indexSpec, indexName) {
                // If the secondary is shutdown for too long, the primary will step down until it
                // can reach the secondary again. In this case, the index build will continue in the
                // background.
                assert.commandWorkedOrFailedWithCode(
                    db.getCollection(collName).createIndex(indexSpec, {name: indexName}),
                    ErrorCodes.InterruptedDueToReplStateChange,
                );
            },
            coll,
            indexSpec,
            indexName,
            sideWrites,
        );

        resumeNodeFp.wait();

        // We should only check that the index build completes after a restart if the index build is
        // not paused on the primary.
        const buildUUID = ResumableIndexBuildTest.restart(
            rst,
            resumeNode,
            resumeNodeColl,
            [[indexName]],
            [{name: resumeNodeFailPointName, useWaitForFailPointForSingleIndexBuild: true}],
            resumeNodeFailPointIteration,
            !primaryFp /* shouldComplete */,
        )[0];

        if (primaryFp) {
            primaryFp.off();

            // Ensure that the index build was completed after unpausing the primary.
            ResumableIndexBuildTest.assertCompleted(
                resumeNode,
                resumeNodeColl,
                [buildUUID],
                [indexName],
            );
        }

        awaitCreateIndex();
        ResumableIndexBuildTest.checkIndexes(
            rst,
            dbName,
            collName,
            [indexName],
            postIndexBuildInserts,
        );
    }

    /**
     * Asserts that the temporary directory for the persisted Sorter data is empty.
     */
    static checkTempDirectoryCleared(primary) {
        const tempDir = primary.dbpath + "/_tmp";

        // If the index build was interrupted for shutdown before anything was inserted into
        // the Sorter, the temp directory may not exist.
        if (!fileExists(tempDir)) return;

        // Ensure that the persisted Sorter data was cleaned up after failing to resume.
        const files = listFiles(tempDir).filter((e) => !e.isDirectory);
        assert.eq(files.length, 0, files);
    }

    /**
     * Runs the resumable index build test specified by the provided index spec on the provided
     * replica set and namespace. This will be used to test that failing to resume an index build
     * during the setup phase will cause the index build to restart from the beginning instead.
     * The provided failpoint will be set on the node on restart to specify how resuming the index
     * build should fail. Documents specified by sideWrites will be inserted during the
     * initialization phase so that they are inserted into the side writes table and processed
     * during the drain writes phase.
     */
    static runFailToResume(
        rst,
        dbName,
        collName,
        indexSpec,
        {failPointAfterStartup, removeTempFilesBeforeStartup},
        sideWrites,
        postIndexBuildInserts,
        failWhileParsing = false,
    ) {
        const primary = rst.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);
        const indexName = "resumable_index_build";

        const awaitCreateIndex = ResumableIndexBuildTest.createIndexWithSideWrites(
            rst,
            function (collName, indexSpec, indexName) {
                assert.commandFailedWithCode(
                    db.getCollection(collName).createIndex(indexSpec, {name: indexName}),
                    ErrorCodes.InterruptedDueToReplStateChange,
                );
            },
            coll,
            indexSpec,
            indexName,
            sideWrites,
            {hangBeforeBuildingIndex: true},
        );

        const buildUUID = ResumableIndexBuildTest.restart(
            rst,
            primary,
            coll,
            [[indexName]],
            [{name: "hangIndexBuildDuringBulkLoadPhase", logIdWithIndexName: 4924400}],
            0,
            false /* shouldComplete */,
            failPointAfterStartup,
            function () {
                if (removeTempFilesBeforeStartup) removeFile(primary.dbpath + "/_tmp");
            },
        )[0];

        awaitCreateIndex();

        // Ensure that the resumable index build failed as expected.
        if (failWhileParsing) {
            checkLog.containsJson(primary, 4916300);
            checkLog.containsJson(primary, 22257);
        } else {
            checkLog.containsJson(primary, 4841701, {
                buildUUID: function (uuid) {
                    return uuid && uuid["uuid"]["$uuid"] === buildUUID;
                },
            });
        }

        // Ensure that the index build was completed after it was restarted.
        ResumableIndexBuildTest.assertCompleted(primary, coll, [buildUUID], [indexName]);

        ResumableIndexBuildTest.checkIndexes(
            rst,
            dbName,
            collName,
            [indexName],
            postIndexBuildInserts,
        );

        const checkLogIdAfterRestart = function (primary, id) {
            rst.stop(primary);
            rst.start(primary, {
                noCleanData: true,
                setParameter: {ramLogMaxLines: kRamLogMaxLines},
            });
            checkLog.containsJson(primary, id);
        };

        if (failWhileParsing) {
            // If we fail while parsing, the persisted Sorter data will only be cleaned up after
            // another restart.
            checkLogIdAfterRestart(primary, 5071100);
            ResumableIndexBuildTest.checkTempDirectoryCleared(primary);
        } else if (removeTempFilesBeforeStartup) {
            // If we fail to resume due to the temp files being missing, the internal idents will
            // be cleaned up right away.
            checkLog.containsJson(primary, 22396);
        } else {
            ResumableIndexBuildTest.checkTempDirectoryCleared(primary);

            // If we fail after parsing, any remaining internal idents will only be cleaned up
            // after another restart.
            checkLogIdAfterRestart(primary, 22257);
        }
    }

    /**
     * Runs the resumable index build test specified by the provided index spec on the provided
     * replica set and namespace. This will be used to test that shutting down the server before
     * completing an index build resumed during the setup phase will cause the index build to
     * restart from the beginning on a subsequent startup.
     * Two failpoints will be provided:
     *     - the first will be used to pause the index build after the createIndexes command.
     *     - the second will be used to pause the index build after resuming at startup.
     * Documents specified by sideWrites will be inserted during the initialization phase so that
     * they are inserted into the side writes table and processed during the drain writes phase.
     */
    static runResumeInterruptedByShutdown(
        rst,
        dbName,
        collName,
        indexSpec,
        indexName,
        failpointBeforeShutdown,
        expectedResumePhase,
        initialDoc,
        sideWrites,
        postIndexBuildInserts,
    ) {
        const primary = rst.getPrimary();
        const coll = primary.getDB(dbName).getCollection(collName);

        assert.commandWorked(coll.insert(initialDoc));

        const awaitCreateIndex = ResumableIndexBuildTest.createIndexWithSideWrites(
            rst,
            function (collName, indexSpec, indexName) {
                assert.commandFailedWithCode(
                    db.getCollection(collName).createIndex(indexSpec, {name: indexName}),
                    ErrorCodes.InterruptedDueToReplStateChange,
                );
            },
            coll,
            indexSpec,
            indexName,
            sideWrites,
            {hangBeforeBuildingIndex: true},
        );

        const failpointAfterStartup = {name: "hangAfterIndexBuildFirstDrain", logId: 20666};

        const buildUUID = ResumableIndexBuildTest.restart(
            rst,
            primary,
            coll,
            [[indexName]],
            [failpointBeforeShutdown],
            0,
            false /* shouldComplete */,
            failpointAfterStartup.name,
        )[0];

        awaitCreateIndex();

        // Ensure that the resume info contains the correct phase to resume from.
        const equalsBuildUUID = function (uuid) {
            return uuid && uuid["uuid"]["$uuid"] === buildUUID;
        };
        checkLog.containsJson(primary, 4841700, {
            buildUUID: equalsBuildUUID,
            details: function (details) {
                return details.phase === expectedResumePhase;
            },
        });

        // Ensure that the resumed index build is paused at 'failpointAfterStartup'.
        checkLog.containsJson(primary, failpointAfterStartup.logId, {buildUUID: equalsBuildUUID});

        // After resuming the index build once, it should no longer be resumable if the server shuts
        // down before index build completes. Therefore, we should not see any Sorter data in the
        // temp directory.
        rst.stop(primary);
        ResumableIndexBuildTest.checkTempDirectoryCleared(primary);

        // Interrupting the resumed index build should make it restart from the beginning on next
        // server startup.
        rst.start(primary, {
            noCleanData: true,
            setParameter: {ramLogMaxLines: kRamLogMaxLines},
        });
        checkLog.containsJson(primary, 20660, {buildUUID: equalsBuildUUID});

        // Ensure that the index build was completed after it was restarted.
        ResumableIndexBuildTest.assertCompleted(primary, coll, [buildUUID], [indexName]);

        ResumableIndexBuildTest.checkIndexes(
            rst,
            dbName,
            collName,
            [indexName],
            postIndexBuildInserts,
        );
    }
};

/**
 * Given a collection, returns the collection where index builds started over `coll` runs.
 * For legacy timeseries collections, the index builds run on the `system.buckets.<coll>` namespace.
 * TODO(SERVER-101609): Remove this function and use `coll` directly
 */
function getTargetCollForIndexBuilds(coll) {
    // For sharded legacy timeseries collections, the `coll` view only exists on the primary shard,
    // so we won't find it when directly targeting a shard. Check for `system.buckets.coll` instead.
    const bucketsColl = getTimeseriesBucketsColl(coll);
    return bucketsColl.exists() ? bucketsColl : coll;
}
