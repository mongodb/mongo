/*
 * A class with helper functions which operate on change streams. The class maintains a list of
 * opened cursors and kills them on cleanup.
 */
import {assertDropAndRecreateCollection} from "jstests/libs/collection_drop_recreate.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
import {indexAccessOpsByName} from "jstests/libs/index_stats_utils.js";
import {getLocalReadCount} from "jstests/libs/local_reads.js";
import {after, afterEach, beforeEach, it} from "jstests/libs/mochalite.js";
import {getCollectionNameFromFullNamespace} from "jstests/libs/namespace_utils.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {getFirstOplogEntry} from "jstests/replsets/rslib.js";
import {isTimestamp} from "jstests/libs/timestamp_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const isMultiversion = Boolean(
    jsTest.options().useRandomBinVersionsWithinReplicaSet ||
        (TestData &&
            (TestData.multiversionBinVersion ||
                TestData.mixedBinVersions ||
                TestData.mongosBinVersion)),
);

const kStepdownErrorCodes = new Set([
    ErrorCodes.FailedToSatisfyReadPreference,
    ErrorCodes.PrimarySteppedDown,
    ErrorCodes.InterruptedDueToReplStateChange,
    ErrorCodes.NotWritablePrimary,
]);

function isStepdownError(err) {
    return kStepdownErrorCodes.has(err.errorCode) || kStepdownErrorCodes.has(err.code);
}

/**
 * Enumeration of the possible types of change streams.
 */
export const ChangeStreamWatchMode = Object.freeze({
    kCollection: 1,
    kDb: 2,
    kCluster: 3,
});

export function watchModeToString(watchMode) {
    switch (watchMode) {
        case ChangeStreamWatchMode.kCollection:
            return "collection";
        case ChangeStreamWatchMode.kDb:
            return "db";
        case ChangeStreamWatchMode.kCluster:
            return "cluster";
    }
}

/**
 * Parses the TestData.watchMode string (as set by the matrix suite overrides)
 * into a ChangeStreamWatchMode value.
 */
export function fromStringToWatchMode(mode) {
    switch (mode) {
        case "collection":
            return ChangeStreamWatchMode.kCollection;
        case "database":
            return ChangeStreamWatchMode.kDb;
        case "cluster":
            return ChangeStreamWatchMode.kCluster;
    }
    throw new Error(`Unknown change stream watch mode: ${mode}`);
}

/**
 * Returns the value of the first pipeline stage's '$changeStream' key if 'cmdObj' is an
 * 'aggregate' command with a non-empty pipeline whose first stage has that key, regardless of the
 * value's type (so a malformed request, e.g. '$changeStream: 1', is still detected). Returns
 * undefined otherwise.
 */
export function getChangeStreamStage(cmdObj) {
    if (
        !cmdObj ||
        !cmdObj.aggregate ||
        !Array.isArray(cmdObj.pipeline) ||
        cmdObj.pipeline.length === 0 ||
        typeof cmdObj.pipeline[0] !== "object" ||
        cmdObj.pipeline[0] === null ||
        !("$changeStream" in cmdObj.pipeline[0])
    ) {
        return undefined;
    }
    return cmdObj.pipeline[0].$changeStream;
}

/**
 * Validates if a 'ChangeStreamHistoryLost' exception contains the expected stable message parts,
 * including the specified timestamp.
 */
export function validateChangeStreamHistoryLostException(expectedTimestamp) {
    return (error) => {
        assert(error instanceof Error, `Got unexpected error type: ${tojson(error)}`);

        // Validate error message prefix.
        assert(
            error.message.includes("Resume of change stream was not possible"),
            `Got unexpected error message prefix for ChangeStreamHistoryLost exception`,
            {error},
        );

        // Validate that expected timestamp is included in the error message.
        const expectedTimestampString = tojson(expectedTimestamp);
        assert(
            error.message.includes(expectedTimestampString),
            `Got unexpected error message timestamp for ChangeStreamHistoryLost exception`,
            {error, expectedTimestampString},
        );
    };
}

/**
 * Returns a truncated json object if the size of 'jsonObj' is greater than 'maxErrorSizeBytes'.
 */
export function tojsonMaybeTruncate(jsonObj) {
    // Maximum size for the json object.
    const maxErrorSizeBytes = 1024 * 1024;

    return tojson(jsonObj).substring(0, maxErrorSizeBytes);
}

/**
 * Helper function used internally by ChangeStreamTest. If no passthrough is active, it is exactly
 * the same as calling db.runCommand. If a passthrough is active and has defined a function
 * 'changeStreamPassthroughAwareRunCommand', then this method will be overridden to allow individual
 * streams to explicitly exempt themselves from being modified by the passthrough.
 */
export function isChangeStreamPassthrough() {
    return typeof changeStreamPassthroughAwareRunCommand != "undefined";
}

/**
 * Helper function to retrieve the type of change stream based on the passthrough suite in which the
 * test is being run. If no passthrough is active, this method returns the kCollection watch mode.
 */
export function changeStreamPassthroughType() {
    return typeof globalThis.ChangeStreamPassthroughHelpers === "undefined"
        ? ChangeStreamWatchMode.kCollection
        : globalThis.ChangeStreamPassthroughHelpers.passthroughType();
}

export function runCommandChangeStreamPassthroughAware(db, cmdObj, noPassthrough) {
    if (!isChangeStreamPassthrough()) {
        return db.runCommand(cmdObj);
    }

    return globalThis.changeStreamPassthroughAwareRunCommand(db, cmdObj, noPassthrough);
}

/**
 * Asserts that the given opType triggers an invalidate entry depending on the type of change
 * stream.
 *     - single collection streams: drop, rename, and dropDatabase.
 *     - whole DB streams: dropDatabase.
 *     - whole cluster streams: none.
 * Returns the invalidate document if there was one, or null otherwise.
 */
/**
 * Checks if the change event is an invalidate event.
 */
export function isInvalidated(change) {
    return change.operationType === "invalidate";
}

/**
 * Checks whether two resume tokens denote the same point.
 *
 * Tokens are compared by value, through their '_data' field (the field the server
 * orders resume tokens by), and not by identity: the same token deserialized from
 * two different responses is two distinct documents. A missing token (nothing to
 * resume from yet) only equals another missing token.
 *
 * @param {Object|null} a - A resume token.
 * @param {Object|null} b - A resume token.
 * @returns {boolean} Whether both tokens denote the same point.
 */
export function resumeTokensEqual(a, b) {
    if (!a || !b) {
        return a === b;
    }
    assert(a.hasOwnProperty("_data"), "Resume token must have _data field", {token: a});
    assert(b.hasOwnProperty("_data"), "Resume token must have _data field", {token: b});
    return bsonWoCompare(a._data, b._data) === 0;
}

export function assertInvalidateOp({cursor, opType}) {
    if (
        !isChangeStreamPassthrough() ||
        (changeStreamPassthroughType() == ChangeStreamWatchMode.kDb && opType == "dropDatabase")
    ) {
        assert.soon(() => cursor.hasNext());
        const invalidate = cursor.next();
        assert.eq(invalidate.operationType, "invalidate");
        assert(!cursor.hasNext());
        assert(cursor.isExhausted());
        assert(cursor.isClosed());
        return invalidate;
    }
    return null;
}

/**
 * Checks whether an object has a nested property at the given dot-separated path.
 * For example, hasAttributeAtPath(obj, 'foo.bar.baz') returns true if obj.foo.bar.baz exists.
 */
function hasAttributeAtPath(obj, path) {
    const parts = path.split(".");
    let curr = obj;
    for (const part of parts) {
        if (!curr || !curr.hasOwnProperty(part)) {
            return false;
        }
        curr = curr[part];
    }
    return true;
}

/**
 * Deletes a property from an object at a specified dot-separated path.
 * For example, deleteAttributeAtPath(obj, 'foo.bar.baz') removes obj.foo.bar.baz if it exists.
 */
function deleteAttributeAtPath(obj, path) {
    const parts = path.split(".");
    let curr = obj;
    for (let i = 0; i < parts.length - 1; i++) {
        if (!curr || !curr.hasOwnProperty(parts[i])) {
            return;
        }
        curr = curr[parts[i]];
    }
    delete curr[parts[parts.length - 1]];
}

export function canonicalizeEventForTesting(event, expected) {
    for (let fieldPath of [
        "_id",
        "clusterTime",
        "txnNumber",
        "lsid",
        "collectionUUID",
        "wallTime",
        "operationDescription",
        "updateDescription",
        "commitTimestamp",
        "nsType",
        // Exclude "recordIdsReplicated" if not explicitly specified in the expected event. This allows
        // standard change-stream tests to work with 'replicatedRecordIds'.
        "operationDescription.recordIdsReplicated",
        "stateBeforeChange.collectionOptions.recordIdsReplicated",
        // Exclude "updateDescription.disambiguatedPaths" if not explicitly specified in the expected
        // event. This is necessary because in v8.2.0, we expose this field unconditionally, but in
        // versions before or after v8.2.0 the field is only exposed if the change stream is opened with
        // '{showExpandedEvents: true}'.
        "updateDescription.disambiguatedPaths",
    ]) {
        if (!hasAttributeAtPath(expected, fieldPath)) {
            deleteAttributeAtPath(event, fieldPath);
        }
    }
    return event;
}

/**
 * Helper function that sets a global variable to `true`, runs the callback and then sets back the
 * global variable to `false`. The global variable can be checked by command overrides to check if
 * the command was executed from inside the ChangeStreamTest fixture or not.
 */
function runInFixture(callback) {
    globalThis.isInsideChangeStreamTestFixture = true;
    try {
        return callback();
    } finally {
        globalThis.isInsideChangeStreamTestFixture = false;
    }
}

/**
 * Returns true if a change stream event matches the given expected event, false otherwise. Ignores
 * the resume token, clusterTime, and other unknowable fields unless they are explicitly listed in
 * the expected event.
 */
function isChangeStreamEventEq(
    actualEvent,
    expectedEvent,
    eventModifier = canonicalizeEventForTesting,
) {
    const testEvent = eventModifier(Object.assign({}, actualEvent), expectedEvent);
    return friendlyEqual(sortDoc(testEvent), sortDoc(expectedEvent));
}

/**
 * Helper to check whether a change event matches the given expected event. Throws assertion failure
 * if change events do not match.
 */
export function assertChangeStreamEventEq(actualEvent, expectedEvent, eventModifier) {
    assert(
        isChangeStreamEventEq(actualEvent, expectedEvent, eventModifier),
        () =>
            "Change events did not match. Expected: " +
            tojsonMaybeTruncate(expectedEvent) +
            ", Actual: " +
            tojsonMaybeTruncate(actualEvent),
        {
            expectedEvent,
            actualEvent,
        },
    );
}

/**
 * Helper to check that the given change events match the expected ones, in order. Throws assertion
 * failure if they do not.
 */
export function assertChangeStreamEventsEq(actualChanges, expectedChanges, eventModifier) {
    assert.eq(
        actualChanges.length,
        expectedChanges.length,
        `Expected ${expectedChanges.length} change events, got ${actualChanges.length}`,
        {actualChanges, expectedChanges},
    );
    for (let i = 0; i < expectedChanges.length; i++) {
        assertChangeStreamEventEq(actualChanges[i], expectedChanges[i], eventModifier);
    }
}

/**
 * Asserts that 'actualChanges' and 'expectedChanges' contain the same change events, in any order.
 *
 * This is a multiset comparison: each actual event must match a distinct expected event (per
 * assertChangeStreamEventEq semantics), so a duplicate actual event cannot stand in for a missing
 * expected one. Use it where event order is not guaranteed, e.g. on sharded topologies where
 * cross-shard event order may not match client issue order.
 */
export function assertChangeStreamEventsEqUnordered(actualChanges, expectedChanges, eventModifier) {
    assert.eq(
        actualChanges.length,
        expectedChanges.length,
        "Change event count mismatch (order ignored)",
        {actualChanges, expectedChanges},
    );

    const remaining = [...expectedChanges];
    for (const actual of actualChanges) {
        const i = remaining.findIndex((expected) =>
            isChangeStreamEventEq(actual, expected, eventModifier),
        );
        assert.neq(i, -1, "No expected event matched the observed event (order ignored)", {
            actual,
            remaining,
        });
        remaining.splice(i, 1);
    }
}

/**
 * Asserts that the observed change events equal the expected ones, with deployment awareness:
 * ordered on replica sets and standalone, unordered on sharded clusters, where cross-shard event
 * order may not match client issue order.
 *
 * The array-based counterpart of ChangeStreamTest.assertNextChangesEqualWithDeploymentAwareness,
 * for tests that drain their cursor themselves (e.g. via plain cursor.next()) rather than through
 * ChangeStreamTest's batchSize:1 batches.
 */
export function assertChangeStreamEventsEqWithDeploymentAwareness(
    db,
    actualChanges,
    expectedChanges,
    eventModifier,
) {
    assert.eq(actualChanges.length, expectedChanges.length, {actualChanges, expectedChanges});
    if (FixtureHelpers.isMongos(db)) {
        assertChangeStreamEventsEqUnordered(actualChanges, expectedChanges, eventModifier);
    } else {
        for (let i = 0; i < expectedChanges.length; i++) {
            assertChangeStreamEventEq(actualChanges[i], expectedChanges[i], eventModifier);
        }
    }
}

/**
 * Asserts that there are no changes waiting on the change stream cursor.
 */
export function assertNoChanges(cursor) {
    assert(!cursor.hasNext(), () => {
        return "Unexpected change set: " + tojson(cursor.toArray());
    });
}

/**
 * Helper to check that each transaction has at most one endOfTransaction event and that no event
 * follows it.
 */
export function assertNoEventsAfterEndOfTransaction(changes) {
    const finishedTransactions = new Set();
    for (const change of changes) {
        assert.eq(
            change.hasOwnProperty("lsid"),
            change.hasOwnProperty("txnNumber"),
            "Found change event with inconsistent lsid and txnNumber: " + tojson(change),
        );
        if (change.hasOwnProperty("lsid")) {
            const txnId = tojsononeline({lsid: change.lsid, txnNumber: change.txnNumber});
            // No event of a transaction may follow its 'endOfTransaction' event, including a
            // second 'endOfTransaction' event.
            assert.eq(
                finishedTransactions.has(txnId),
                false,
                "Found change event past endOfTransaction: " + tojson(change),
            );
            if (change.operationType == "endOfTransaction") {
                finishedTransactions.add(txnId);
            }
        }
    }
}

/**
 * Validates the 'commitTimestamp' field of the transactional events in 'events' against the
 * per-transaction state in 'commitTimestamps', a Map from transaction id to the 'commitTimestamp'
 * observed for that transaction. A transaction whose events carry the field maps to the Timestamp
 * value; one whose events do not maps to 'undefined'.
 *
 * The field is optional: it is present for every event of a cross-shard transaction and absent for
 * every event of a replica-set or single-shard transaction. The first event observed for a
 * transaction fixes whether the field is present; every later event of the same transaction must
 * agree on both presence and value. Events without an 'lsid' are ignored.
 */
export function verifyTransactionCommitTimestamps(events, commitTimestamps) {
    for (const change of events) {
        if (!change.hasOwnProperty("lsid")) {
            continue;
        }
        const txnId = tojsononeline({lsid: change.lsid, txnNumber: change.txnNumber});
        const hasCommitTimestamp = change.hasOwnProperty("commitTimestamp");
        if (!commitTimestamps.has(txnId)) {
            // Record the first event's state. 'undefined' represents the absence of the field, so
            // that later events are checked for presence as well as value.
            commitTimestamps.set(txnId, hasCommitTimestamp ? change.commitTimestamp : undefined);
            continue;
        }
        const expectedCommitTimestamp = commitTimestamps.get(txnId);
        assert.eq(
            hasCommitTimestamp,
            expectedCommitTimestamp !== undefined,
            "transactional change event disagrees with an earlier event of the same transaction " +
                "about carrying a commitTimestamp",
            {change, txnId, expectedCommitTimestamp},
        );
        if (hasCommitTimestamp) {
            assert.eq(
                change.commitTimestamp,
                expectedCommitTimestamp,
                "transactional change event has a different commitTimestamp than an earlier event " +
                    "of the same transaction",
                {change, txnId},
            );
        }
    }
}

/**
 * Asserts that 'events' contains exactly one endOfTransaction for the transaction identified by
 * 'lsid' and that every other event of that transaction precedes it. When 'txnNumber' is provided,
 * also asserts that the endOfTransaction carries it; when 'expectedInserts' is provided, also
 * asserts that the transaction produced exactly that many insert events.
 */
export function assertSingleTrailingEndOfTransaction(
    events,
    {lsid, txnNumber, expectedInserts} = {},
) {
    const isTxnEvent = (e) => e.hasOwnProperty("lsid") && bsonWoCompare(e.lsid.id, lsid.id) === 0;
    const eotIndices = [];
    let txnInserts = 0;
    events.forEach((e, i) => {
        if (!isTxnEvent(e)) {
            return;
        }
        if (e.operationType === "endOfTransaction") {
            eotIndices.push(i);
        } else if (e.operationType === "insert") {
            ++txnInserts;
        }
    });
    assert.eq(1, eotIndices.length, {msg: "expected exactly one endOfTransaction", events});
    const eotIndex = eotIndices[0];
    for (let i = 0; i < events.length; i++) {
        if (i !== eotIndex && isTxnEvent(events[i])) {
            assert.lt(i, eotIndex, {msg: "transaction event after endOfTransaction", events});
        }
    }
    if (txnNumber !== undefined) {
        assert.eq(txnNumber, events[eotIndex].txnNumber, {events});
    }
    if (expectedInserts !== undefined) {
        assert.eq(expectedInserts, txnInserts, {msg: "unexpected number of txn inserts", events});
    }
}

/**
 * Asserts whether an endOfTransaction event carries a commit timestamp, which only cross-shard
 * transactions have.
 */
export function assertCommitTimestamp(eot, expected) {
    if (expected) {
        assert(isTimestamp(eot.commitTimestamp), "expected a commitTimestamp", {eot});
    } else {
        assert(!eot.hasOwnProperty("commitTimestamp"), "unexpected commitTimestamp", {eot});
    }
}

/**
 * Repeatedly reads one event at a time from the change stream 'cursor' until 'predicate(event)'
 * returns true, and returns the events observed. The matching event is included in the result only
 * when 'includeMatch' is true (the default). The wait is bounded by 'assert.soon', so a matching
 * event that never arrives fails the assertion rather than hanging.
 */
export function collectUntil(cst, cursor, predicate, {includeMatch = true, msg} = {}) {
    const events = [];
    assert.soon(
        () => {
            const [event] = cst.getNextChanges(cursor, 1);
            if (predicate(event)) {
                if (includeMatch) {
                    events.push(event);
                }
                return true;
            }
            events.push(event);
            return false;
        },
        () => `${msg ?? "did not observe a matching event"}: ${tojsonMaybeTruncate(events)}`,
        undefined,
        0,
    );
    return events;
}

/**
 * Collects change events from 'cursor' until the sentinel insert into 'sentinelColl' is observed;
 * returns the events seen before the sentinel.
 */
export function collectUntilSentinel(cst, cursor, sentinelColl, sentinelId) {
    return collectUntil(
        cst,
        cursor,
        (event) =>
            event.operationType === "insert" &&
            event.ns &&
            event.ns.coll === sentinelColl &&
            bsonWoCompare(event.documentKey._id, sentinelId) === 0,
        {
            includeMatch: false,
            msg: `did not observe sentinel event in ${sentinelColl} with _id ${tojsonMaybeTruncate(sentinelId)}`,
        },
    );
}

/**
 * Collects change events from 'cursor' until the stream is invalidated; returns every event
 * including the trailing invalidate.
 */
export function collectUntilInvalidate(cst, cursor) {
    return collectUntil(cst, cursor, (event) => event.operationType === "invalidate", {
        msg: "did not observe an invalidate event",
    });
}

/**
 * The error code with which the pipelines of 'kFailingUserStagePipelines' fail.
 */
export const kFailingUserStageError = 31393;

/**
 * A stage that stops the optimizer from pushing the stages after it down to the shards, so that
 * they run on the router.
 */
export const kKeepOnRouter = Object.freeze({$_internalInhibitOptimization: {}});

/**
 * User pipelines that each fail with code 31393 ($bsonSize of a string) on any event whose
 * fullDocument.name is a string. One per stage kind that can fail in a user pipeline.
 */
export const kFailingUserStagePipelines = Object.freeze({
    addFields: Object.freeze([{$addFields: {sz: {$bsonSize: "$fullDocument.name"}}}]),
    project: Object.freeze([{$project: {sz: {$bsonSize: "$fullDocument.name"}}}]),
    redact: Object.freeze([
        {$redact: {$cond: [{$gte: [{$bsonSize: "$fullDocument.name"}, 0]}, "$$KEEP", "$$PRUNE"]}},
    ]),
});

/**
 * Returns a user pipeline which fails with 'kFailingUserStageError', as $bsonSize of a string does,
 * on the events of 'operationType' only.
 */
export function failOnOperationType(operationType) {
    return [
        {
            $addFields: {
                sz: {
                    $cond: [
                        {$eq: ["$operationType", operationType]},
                        {$bsonSize: "$operationType"},
                        0,
                    ],
                },
            },
        },
    ];
}

/**
 * The change stream option which opts a stream in to receiving errors as events.
 */
export const kErrorsAsEventsOptIn = {showErrorsAsEvents: true};

/**
 * Skips the test if 'showErrorsAsEvents' is not available on 'conn', i.e. if
 * featureFlagChangeStreamEmitErrorEvents is not enabled at the current FCV. Runs 'teardown', if
 * given, before quitting.
 */
export function skipTestIfErrorsAsEventsDisabled(conn, teardown) {
    if (!FeatureFlagUtil.isPresentAndEnabled(conn, "ChangeStreamEmitErrorEvents")) {
        jsTest.log.info(
            "Skipping test: featureFlagChangeStreamEmitErrorEvents is not enabled at the current FCV",
        );
        if (teardown) {
            teardown();
        }
        quit();
    }
}

/**
 * Values of the 'name' field of a document: it fails in the pipelines of
 * 'kFailingUserStagePipelines' if it is a string, and does not if it is an object.
 */
export const kFailingName = "fails";
export const kGoodName = {};

/**
 * The size of a string which, in an update with 'updateLookup' or in a replacement, yields an event
 * about twice the maximum deliverable size.
 */
export const kLargeStringSize = 16 * 1024 * 1024 - bsonsize({_id: 1, a: "", name: "fails"}) - 1024;

/**
 * Declares, for the calling describe, the collection 'collName' of 'testDB' and a ChangeStreamTest
 * which are recreated for each test case, and returns the state holding them as 'coll' and 'cst'
 * together with:
 *  - open(pipeline, options): opens a stream of 'watchMode' (a ChangeStreamWatchMode, by default
 *    the collection) with an empty first batch, so that every result is read with a getMore.
 *  - insertDocs(names): writes one document per entry of 'names', with _ids from 1.
 * The 'cst' of a whole-cluster stream runs its commands on the admin database.
 */
export function setUpChangeStreamTest(
    testDB,
    collName,
    watchMode = ChangeStreamWatchMode.kCollection,
) {
    const state = {};

    beforeEach(function () {
        state.coll = assertDropAndRecreateCollection(testDB, collName);
        state.cst = new ChangeStreamTest(ChangeStreamTest.getDBForChangeStream(watchMode, testDB));
    });

    afterEach(function () {
        state.cst.cleanUp();
    });

    after(function () {
        assert.commandWorked(testDB.dropDatabase());
    });

    state.open = function (pipeline, options = {}) {
        return state.cst.startWatchingChanges({
            pipeline: [
                {$changeStream: state.cst.getChangeStreamStage(watchMode, null, null, options)},
                ...pipeline,
            ],
            collection: watchMode == ChangeStreamWatchMode.kCollection ? state.coll : 1,
            aggregateOptions: {cursor: {batchSize: 0}},
        });
    };

    state.insertDocs = function (names, coll = state.coll) {
        names.forEach((name, i) => assert.commandWorked(coll.insert({_id: 1 + i, name})));
    };

    return state;
}

/**
 * Asserts that 'actual' holds an error event for each failing name of 'names', and the reference
 * event otherwise. The names are matched to the events by the _id of the inserted document, which
 * is 1 + the index of its name.
 */
export function assertEventsForNames(actual, referenceEvents, names) {
    actual.forEach((event, i) => {
        if (names[referenceEvents[i].documentKey._id - 1] === kFailingName) {
            assertUserPipelineErrorEvent(event, referenceEvents[i], {code: kFailingUserStageError});
        } else {
            assert.eq(event.operationType, "insert", event);
            assert.eq(event._id, referenceEvents[i]._id, event);
        }
    });
}

/**
 * Asserts 'event' is a per-event error event for 'failingEvent': operationType "error",
 * error.source "user-pipeline", and _id/clusterTime/wallTime/ns/documentKey equal to those of
 * 'failingEvent'. Checks error.code/codeName/message only when 'code' is given. When
 * 'expectNoShardId' is true, asserts error.shardId is absent.
 */
export function assertUserPipelineErrorEvent(
    event,
    failingEvent,
    {code, expectNoShardId = false} = {},
) {
    assert.eq(event.operationType, "error", event);
    assert.eq(event.error.source, "user-pipeline", event);
    for (const field of ["_id", "clusterTime", "wallTime", "ns", "documentKey"]) {
        assert.eq(event[field], failingEvent[field], {field, event, failingEvent});
    }
    if (code !== undefined) {
        assert.eq(event.error.code, code, event);
        assert(typeof event.error.codeName === "string" && event.error.codeName.length > 0, event);
        assert(typeof event.error.message === "string" && event.error.message.length > 0, event);
    }
    if (expectNoShardId) {
        assert(!event.error.hasOwnProperty("shardId"), event);
    }
}

/**
 * Asserts 'event' is a resume-gap error event: operationType "error", error.source "resume-gap",
 * error.codeName 'codeName' (ChangeStreamHistoryLost or ChangeStreamResumedTokenFilteredOut), _id
 * equal to 'token', skippedClusterTimeRange equal to {from, to}, and wallTime/ns/documentKey
 * absent. error.earliestOplogTimestamp must equal 'earliestOplogTimestamp' for
 * ChangeStreamHistoryLost and be absent for ChangeStreamResumedTokenFilteredOut. error.shardId is
 * checked only when 'shardId' is given.
 */
export function assertResumeGapEvent(
    event,
    {codeName, token, from, to, earliestOplogTimestamp, shardId},
) {
    assert.eq(event.operationType, "error", event);
    assert.eq(event.error.source, "resume-gap", event);
    assert.eq(event.error.codeName, codeName, event);
    assert.eq(event._id, token, event);
    assert.eq(event.error.skippedClusterTimeRange, {from, to}, event);
    for (const field of ["wallTime", "ns", "documentKey"]) {
        assert(!event.hasOwnProperty(field), {field, event});
    }
    if (codeName === "ChangeStreamHistoryLost") {
        assert.eq(event.error.earliestOplogTimestamp, earliestOplogTimestamp, event);
    } else {
        assert(!event.error.hasOwnProperty("earliestOplogTimestamp"), event);
    }
    if (shardId !== undefined) {
        assert.eq(event.error.shardId, shardId, event);
    }
}

/**
 * Inserts documents with a large string into 'coll' with majority write concern until the first
 * majority-readable oplog entry of 'primary' is newer than 'ts', i.e. the oplog has rolled over
 * past 'ts'. Asserts after 'timeoutMS'. Each retry of the condition inserts a batch of documents,
 * since a retry only happens every few hundred milliseconds, which would take very long to fill an
 * oplog of the default size with one document at a time.
 */
export function rollOplogPast(primary, coll, ts, timeoutMS = 10 * 60 * 1000) {
    const largeStr = "abcdefghi".repeat(4 * 1024);
    const kBatchSize = 50;
    assert.soon(
        () => {
            if (bsonWoCompare(ts, getFirstOplogEntry(primary, {readConcern: "majority"}).ts) < 0) {
                return true;
            }
            const batch = [];
            for (let i = 0; i < kBatchSize; ++i) {
                batch.push({long_str: largeStr});
            }
            assert.commandWorked(coll.insertMany(batch, {writeConcern: {w: "majority"}}));
            return false;
        },
        "Timeout waiting for oplog to roll over on primary",
        timeoutMS,
    );
}

/**
 * Time-based oplog retention would prevent 'rollOplogPast()' from converging (disaggregated
 * storage retains 24h of oplog by default). This lowers the retention of 'primary' to a
 * negligible value when needed and returns a zero-argument function restoring the original
 * retention; call it once the test is done rolling the oplog. Works on both regular and
 * disaggregated storage: it lowers the retention whenever any is configured, regardless of the
 * storage flavor.
 */
export function lowerOplogRetentionForRollover(primary) {
    const res = assert.commandWorked(primary.adminCommand({serverStatus: 1}));
    const originalRetentionHours = res.oplogTruncation?.oplogMinRetentionHours ?? 0;
    if (originalRetentionHours === 0) {
        return () => {};
    }
    assert.commandWorked(
        primary.adminCommand({replSetResizeOplog: 1, minRetentionHours: 0.000001}),
    );
    return function () {
        assert.commandWorked(
            primary.adminCommand({
                replSetResizeOplog: 1,
                minRetentionHours: originalRetentionHours,
            }),
        );
    };
}

/**
 * Waits until the first majority-readable oplog entry of 'primary' stops advancing. Truncation runs
 * in the background, so right after 'rollOplogPast' returns the first entry can still jump forward.
 * A test which reads the earliest oplog entry, or resumes a change stream, in that window races
 * with the truncation.
 */
export function waitForOplogTruncationToSettle(primary, timeoutMS = 60 * 1000) {
    let previous = getFirstOplogEntry(primary, {readConcern: "majority"}).ts;
    assert.soon(
        () => {
            const current = getFirstOplogEntry(primary, {readConcern: "majority"}).ts;
            const settled = bsonWoCompare(previous, current) === 0;
            previous = current;
            return settled;
        },
        "Timeout waiting for oplog truncation to settle",
        timeoutMS,
    );
}

export function isResumableChangeStreamError(error) {
    return "errorLabels" in error && error.errorLabels.includes("ResumableChangeStreamError");
}

/**
 * Polls getMore until it fails with the expected error. Returns the failing getMore response.
 */
export function assertGetMoreFailsWithExpectedError({db, cursorId, collName, expectedError, msg}) {
    let errorResponse;
    assert.soon(function () {
        const res = db.runCommand({getMore: cursorId, collection: collName});
        if (res.ok === 0) {
            assert(expectedError(res), "Unexpected error: " + tojson(res), {res});
            errorResponse = res;
            return true;
        }
        return false;
    }, msg);
    return errorResponse;
}

/**
 * Verify that 'resumeToken' is not a resume token from a control event. Currently only tests for "namespacePlacementChanged" events.
 */
export function assertNoControlEventToken(resumeToken) {
    const decodedPbrt = decodeResumeToken(resumeToken);
    if (decodedPbrt.tokenType !== highWaterMarkResumeTokenType) {
        const opType = decodedPbrt.eventIdentifier && decodedPbrt.eventIdentifier.operationType;
        assert.neq(
            opType,
            "namespacePlacementChanged",
            "postBatchResumeToken is the resume token of an internally swallowed " +
                "control event and cannot be resumed",
            {pbrt: resumeToken, decodedPbrt},
        );
    }
}

// Top-level change event fields that the end-of-transaction ordering validation relies on. A
// pipeline that removes or rewrites any of them delivers post-pipeline documents the validation
// can no longer interpret, so the check is skipped for such streams.
const kEndOfTransactionOrderingFields = ["lsid", "txnNumber", "operationType"];

// Top-level change event fields that the commit-timestamp validation relies on. The 'lsid' and
// 'txnNumber' fields identify the transaction an event belongs to; the 'commitTimestamp' field is
// the value being validated. All three must survive the pipeline untouched.
const kCommitTimestampFields = ["lsid", "txnNumber", "commitTimestamp"];

// Returns true if the '$project' specification provably retains every field in 'fieldNames'.
function _projectPreservesFields(spec, fieldNames) {
    if (!spec || typeof spec !== "object" || Array.isArray(spec)) {
        return false;
    }
    const entries = Object.entries(spec);
    // A projection is an inclusion projection as soon as it includes any field. Otherwise it is
    // an exclusion projection that keeps every field it does not explicitly exclude.
    const isInclusionProjection = entries.some(([field, value]) => value !== 0 && value !== false);
    if (isInclusionProjection) {
        // A field survives only if it is included in full, either via a literal "1"/"true" or
        // via an exact self-reference.
        return fieldNames.every((fieldName) =>
            entries.some(
                ([field, value]) =>
                    field === fieldName &&
                    (value === 1 || value === true || value === "$" + fieldName),
            ),
        );
    }
    // Exclusion projection: every field survives unless it is explicitly excluded. Excluding a
    // subfield (e.g. "lsid.uid") keeps the top-level field itself.
    return entries.every(([field]) => !fieldNames.includes(field));
}

// Returns true if 'stage' provably leaves every field in 'fieldNames' untouched at the top
// level of the documents it emits. The analysis is deliberately conservative: it returns false
// for any stage it cannot reason about, so the end-of-transaction validation is skipped rather
// than failing on events that the pipeline legitimately transformed.
function _stagePreservesFields(stage, fieldNames) {
    if (!stage || typeof stage !== "object" || Array.isArray(stage)) {
        return false;
    }
    const stageNames = Object.keys(stage);
    if (stageNames.length !== 1) {
        return false;
    }
    const stageName = stageNames[0];
    const spec = stage[stageName];

    // Stages that never add, remove, or rewrite top-level fields.
    if (["$match", "$sort", "$limit", "$skip", "$sample"].includes(stageName)) {
        return true;
    }

    const topLevelField = (path) => String(path).split(".")[0];

    if (stageName === "$addFields" || stageName === "$set") {
        return (
            spec !== null &&
            typeof spec === "object" &&
            !Array.isArray(spec) &&
            Object.keys(spec).every((field) => !fieldNames.includes(topLevelField(field)))
        );
    }

    if (stageName === "$unset") {
        const fields = Array.isArray(spec) ? spec : [spec];
        // Removing a subfield (e.g. "lsid.uid") leaves the top-level field present.
        return fields.every((field) => !fieldNames.includes(field));
    }

    if (stageName === "$project") {
        return _projectPreservesFields(spec, fieldNames);
    }

    return false;
}

// Returns true if 'path' provably leaves the transaction-identity subfields untouched. The
// transaction validations key events by the whole 'lsid' and by 'txnNumber', so removing or
// rewriting an 'lsid' subfield that distinguishes sessions would collapse distinct transactions
// into one validation key and make the validations fail on legitimate data. The one exception is
// 'lsid.uid', which is the same for every session of a user and therefore does not distinguish
// transactions; tests routinely project it away because it cannot be derived from the session.
function _pathPreservesTransactionIdentity(path) {
    const str = String(path);
    return !str.startsWith("lsid.") || str === "lsid.uid";
}

// Returns true if 'stage' provably leaves the transaction-identity subfields untouched. The
// top-level field checks in _stagePreservesFields already reject removing or rewriting the whole
// 'lsid' (or 'txnNumber'); this additionally rejects '$unset' and '$project' paths that remove or
// rewrite an 'lsid' subfield.
function _stagePreservesTransactionIdentity(stage) {
    if (!stage || typeof stage !== "object" || Array.isArray(stage)) {
        return false;
    }
    let paths = [];
    if (stage.$unset !== undefined) {
        paths = Array.isArray(stage.$unset) ? stage.$unset : [stage.$unset];
    } else if (stage.$project !== undefined && !Array.isArray(stage.$project)) {
        paths = Object.keys(stage.$project);
    }
    return paths.every(_pathPreservesTransactionIdentity);
}

// Returns true if 'pipeline' is a change stream pipeline whose stages after the leading
// '$changeStream' stage provably preserve every field in 'fieldNames' and the transaction-identity
// subfields, so that a validation depending on those fields can be applied to the events the
// stream delivers.
function _pipelinePreservesFields(pipeline, fieldNames) {
    if (!pipeline || pipeline.length === 0) {
        return false;
    }
    // The fields are produced by the '$changeStream' stage, which must be the first stage. Only
    // skip it once it has been confirmed to be that stage.
    if (!pipeline[0] || !pipeline[0].$changeStream) {
        return false;
    }
    return pipeline
        .slice(1)
        .every(
            (stage) =>
                _stagePreservesFields(stage, fieldNames) &&
                _stagePreservesTransactionIdentity(stage),
        );
}

// Returns true if 'pipeline' is a change stream pipeline whose stages after the leading
// '$changeStream' stage provably preserve the fields the end-of-transaction ordering check needs.
export function pipelinePreservesEndOfTransactionMetadata(pipeline) {
    return _pipelinePreservesFields(pipeline, kEndOfTransactionOrderingFields);
}

// Returns true if 'pipeline' is a change stream pipeline whose stages after the leading
// '$changeStream' stage provably preserve the fields the commit-timestamp check needs.
export function pipelinePreservesCommitTimestampMetadata(pipeline) {
    return _pipelinePreservesFields(pipeline, kCommitTimestampFields);
}

export function ChangeStreamTest(_db, options) {
    // Keeps track of cursors opened during the test so that we can be sure to
    // clean them up before the test completes.
    let _allCursors = new CursorList();
    // Map to store cursor-specific data
    let _cursorData = new Map();
    // Each cursor gets a stable key that survives the server closing it and replacing its id
    // with 0. Keying state by the wire cursor id would make the final batch of every closed
    // stream share the single "0" entry, losing the preceding token of the stream being read.
    let _nextCursorKey = 0;
    const _cursorKeyFor = (cursor) => cursor._changeStreamTestCursorKey ?? String(cursor.id);
    let self = this;
    options = options || {};
    const eventModifier = options.eventModifier || canonicalizeEventForTesting;
    const _extraRetryableErrors = options.extraRetryableErrors || [];

    function _isRetryableError(error) {
        return isResumableChangeStreamError(error) || _extraRetryableErrors.includes(error.code);
    }

    function _getResumeTokenComparable(token) {
        assert(token, "Resume token must be present", {token});
        assert.eq(typeof token, "object", "Resume token must be an object", {token});
        assert(token.hasOwnProperty("_data"), "Resume token must have _data field", {token});
        assert.eq(typeof token._data, "string", "Resume token must have string _data field", {
            token,
        });
        return token._data;
    }

    // Returns true if the given change stream pipeline opted into end-of-transaction events by
    // setting 'showEndOfTransaction' to "required" or "whenAvailable". Only such streams can
    // observe 'endOfTransaction' events.
    function _usesShowEndOfTransaction(pipeline) {
        if (!pipeline || pipeline.length === 0) {
            return false;
        }
        const stage = pipeline[0];
        const options = stage && stage.$changeStream ? stage.$changeStream : {};
        return (
            options.showEndOfTransaction === "required" ||
            options.showEndOfTransaction === "whenAvailable"
        );
    }

    // Returns true if the given change stream pipeline was opened with 'showCommitTimestamp',
    // which is what makes the server emit the 'commitTimestamp' field on change events at all.
    function _usesShowCommitTimestamp(pipeline) {
        if (!pipeline || pipeline.length === 0) {
            return false;
        }
        const stage = pipeline[0];
        const options = stage && stage.$changeStream ? stage.$changeStream : {};
        return options.showCommitTimestamp === true;
    }

    // Lazily determines whether the end-of-transaction ordering check may run. It requires the
    // feature to be usable on this fixture and the test not to be a multiversion test.
    // 'isEndOfTransactionUsable' inspects every node in the fixture, so the result is cached; a
    // caller may also supply it through options.endOfTransactionUsable.
    let _endOfTransactionUsable = options.endOfTransactionUsable;
    function _canVerifyEndOfTransactionOrdering() {
        if (_endOfTransactionUsable == null) {
            _endOfTransactionUsable = isEndOfTransactionUsable(_db);
        }
        return _endOfTransactionUsable;
    }

    // Asserts that a transaction produces exactly one 'endOfTransaction' event and that no event
    // of that transaction, including a second 'endOfTransaction', is observed after it. The set of
    // finished transactions is tracked per cursor, so the check spans batches as well as the events
    // within a batch, in order.
    //
    // Tracking these transactions can in theory cause unbounded memory usage, but this is not a
    // concern: the tracking is limited to the transactions executed by the currently active
    // cursors, and the number of transactions is typically quite low. This is test-only
    // instrumentation and does not affect production.
    function _verifyEndOfTransactionOrdering(cursorInfo, events) {
        if (!events) {
            return;
        }
        if (!cursorInfo.finishedTransactions) {
            cursorInfo.finishedTransactions = new Set();
        }
        const finishedTransactions = cursorInfo.finishedTransactions;
        for (const change of events) {
            assert.eq(
                change.hasOwnProperty("lsid"),
                change.hasOwnProperty("txnNumber"),
                "Found change event with inconsistent lsid and txnNumber",
                {change},
            );
            if (!change.hasOwnProperty("lsid")) {
                continue;
            }
            const txnId = tojsononeline({lsid: change.lsid, txnNumber: change.txnNumber});
            // No event of a transaction may follow its 'endOfTransaction' event, including a
            // second 'endOfTransaction' event, so this check must run before branching on the
            // operation type rather than only in the non-'endOfTransaction' branch.
            assert(
                !finishedTransactions.has(txnId),
                "Observed a transactional change event for a transaction whose " +
                    "endOfTransaction event was already received",
                {change, txnId},
            );
            if (change.operationType === "endOfTransaction") {
                finishedTransactions.add(txnId);
            }
        }
    }

    // Records and validates the 'commitTimestamp' of the transactional events observed on a cursor.
    // The first event seen for a transaction is recorded per cursor, fixing whether the field is
    // present; every later event of the same transaction must agree on presence and value, so the
    // check spans batches. This is independent of the end-of-transaction ordering check and runs
    // whenever the stream exposes the field (see startWatchingChanges).
    function _verifyTransactionCommitTimestamps(cursorInfo, events) {
        if (!events) {
            return;
        }
        if (!cursorInfo.transactionCommitTimestamps) {
            cursorInfo.transactionCommitTimestamps = new Map();
        }
        verifyTransactionCommitTimestamps(events, cursorInfo.transactionCommitTimestamps);
    }

    // Carries the end-of-transaction validation state over from 'fromCursorInfo' to
    // 'toCursorInfo'. A restarted stream is a continuation of the same logical stream, so events
    // observed after the restart must still be validated against transactions observed before it.
    // The collections are copied rather than shared, so that independently opened streams and the
    // obsolete source cursor cannot affect one another.
    function _copyEndOfTransactionState(fromCursorInfo, toCursorInfo) {
        if (fromCursorInfo.finishedTransactions) {
            toCursorInfo.finishedTransactions = new Set([
                ...(toCursorInfo.finishedTransactions || []),
                ...fromCursorInfo.finishedTransactions,
            ]);
        }
        if (fromCursorInfo.transactionCommitTimestamps) {
            toCursorInfo.transactionCommitTimestamps = new Map([
                ...(toCursorInfo.transactionCommitTimestamps || []),
                ...fromCursorInfo.transactionCommitTimestamps,
            ]);
        }
    }

    function updateResumeToken(cursor, changeEvents) {
        // This isn't fool proof since anyone can just a getMore command on the raw cursor.
        const cursorKey = _cursorKeyFor(cursor);
        if (!_cursorData.has(cursorKey)) {
            _cursorData.set(cursorKey, {});
        }
        const cursorInfo = _cursorData.get(cursorKey);

        const events = changeEvents && changeEvents.length > 0 ? changeEvents : null;

        // Verify that all events of a transaction that expose a 'commitTimestamp' agree on it.
        // Whether the check applies to this stream was decided once, when the cursor was opened
        // (see startWatchingChanges).
        if (cursorInfo.verifyCommitTimestamp) {
            _verifyTransactionCommitTimestamps(cursorInfo, events);
        }

        // Verify that the stream never observes a transactional event after the
        // 'endOfTransaction' event of the same transaction. Whether the check applies to this
        // stream was decided once, when the cursor was opened (see startWatchingChanges).
        if (cursorInfo.verifyEndOfTransactionOrdering) {
            _verifyEndOfTransactionOrdering(cursorInfo, events);
        }

        const getRequestedResumeToken = () => {
            if (!cursorInfo || !cursorInfo.pipeline || cursorInfo.pipeline.length === 0) {
                return null;
            }
            const stage = cursorInfo.pipeline[0];
            const options = stage && stage.$changeStream ? stage.$changeStream : {};
            return options.resumeAfter || options.startAfter || null;
        };

        // Verify that 'current' sorts greater-or-equal to 'requested'.
        const assertNotRegressed = (current, requested, label) => {
            assert.gte(
                bsonWoCompare(
                    _getResumeTokenComparable(current),
                    _getResumeTokenComparable(requested),
                ),
                0,
                label + " regressed below the preceding token",
                {requested, current},
            );
        };

        // The server must never return a resume token that sorts before the last token observed
        // on this stream. The resume/start point requested by the caller is the baseline only
        // until a token has been recorded: it is fixed for the lifetime of the cursor, while the
        // stream can advance well past it.
        const requestedToken = getRequestedResumeToken();
        // 'startAtOperationTime' has no resume token to compare against, so check the first
        // token the stream returns directly against the requested timestamp.
        const startAtOperationTime = cursorInfo.pipeline?.[0]?.$changeStream?.startAtOperationTime;
        if (!cursorInfo.resumeToken && startAtOperationTime) {
            const firstToken = events ? events[0]._id : cursor.postBatchResumeToken;
            if (firstToken) {
                assert.gte(
                    timestampCmp(decodeResumeToken(firstToken).clusterTime, startAtOperationTime),
                    0,
                    "First resume token is before startAtOperationTime",
                    {firstToken, startAtOperationTime},
                );
            }
        }
        let previousToken = cursorInfo.resumeToken || requestedToken || null;

        // Check every event token in order. They must not regress, but need not be strictly
        // monotonic: some DDL/resharding events (e.g. reshardBlockingWrites) are emitted once
        // per shard, and the resume token does not include the recipient shard id, so events
        // from different shards may produce exactly the same resume token.
        if (events) {
            for (let i = 0; i < events.length; i++) {
                const eventToken = events[i]._id;
                if (previousToken) {
                    assertNotRegressed(eventToken, previousToken, "event token at index " + i);
                }
                previousToken = eventToken;
            }
        }

        // Check the postBatchResumeToken against the previous token (last event, or
        // requested/previous if no events). PBRT must not regress.
        if (cursor.postBatchResumeToken) {
            if (previousToken) {
                assertNotRegressed(
                    cursor.postBatchResumeToken,
                    previousToken,
                    "postBatchResumeToken",
                );
            }

            // A PBRT that is an event token must be a resumable event. The v2 change stream
            // reader swallows internal control events before they reach
            // DSCSEnsureResumeTokenPresent, so their event tokens are not resumable and must
            // never be exposed as a PBRT.
            assertNoControlEventToken(cursor.postBatchResumeToken);
            previousToken = cursor.postBatchResumeToken;
        }

        // Persist the latest seen resume token for the next getMore.
        cursorInfo.resumeToken = previousToken;
    }

    function addResumeToken(pipeline, resumeToken) {
        let csStage = pipeline[0]["$changeStream"];
        // Only one resume option is allowed. Clear any previously set resume
        // options before setting resumeAfter (mirrors the server-side logic in
        // change_stream_topology_helpers.cpp::replaceResumeTokenAndVersionInCommand).
        delete csStage["startAtOperationTime"];
        delete csStage["startAfter"];
        csStage["resumeAfter"] = resumeToken;
        pipeline[0] = {$changeStream: csStage};
        return pipeline;
    }

    /**
     * Starts a change stream cursor with the given pipeline on the given collection. It uses
     * the 'aggregateOptions' if provided and saves the cursor so that it can be cleaned up later.
     * If 'doNotModifyInPassthroughs' is 'true' and the test is running in a $changeStream
     * upconversion passthrough, then this stream will not be modified and will run as though no
     * passthrough were active.
     *
     * Returns the cursor returned by the 'aggregate' command.
     */
    self.startWatchingChanges = function ({
        pipeline,
        collection,
        aggregateOptions,
        doNotModifyInPassthroughs,
        querySettings,
    }) {
        aggregateOptions = aggregateOptions || {};
        aggregateOptions.cursor = aggregateOptions.cursor || {batchSize: 1};

        // The 'collection' argument may be a collection name, DBCollection object, or '1' which
        // indicates all collections in _db.
        assert(
            collection instanceof DBCollection ||
                typeof collection === "string" ||
                collection === 1,
        );
        const collName = collection instanceof DBCollection ? collection.getName() : collection;

        return runInFixture(() => {
            const cmdObj = Object.merge({aggregate: collName, pipeline}, aggregateOptions);
            if (querySettings) {
                cmdObj.querySettings = querySettings;
            }

            // Maximum number of tries, i.e. 1 initial attempt + 3 retries.
            // If adjusting this value in the future, be sure to constraint the maximum backoff time
            // below to avoid overly long sleeps.
            const maxTries = 4;
            let res;
            for (let attemptNumber = 1; attemptNumber <= maxTries; attemptNumber++) {
                const logProgress = (msg, data) => {
                    jsTest.log.info(msg, Object.assign({attempt: attemptNumber, cmdObj}, data));
                };

                logProgress("ChangeStreamTest.startWatchingChanges", {});
                try {
                    res = assert.commandWorked(
                        runCommandChangeStreamPassthroughAware(
                            _db,
                            cmdObj,
                            doNotModifyInPassthroughs,
                        ),
                    );
                    break;
                } catch (e) {
                    logProgress("ChangeStreamTest.startWatchingChanges: command failed", {
                        code: e.code,
                        error: e.message,
                    });

                    if (attemptNumber === maxTries || !_isRetryableError(e)) {
                        throw e;
                    }

                    // Exponential backoff, sleep for 10, 100, 1000ms before retrying.
                    sleep(Math.pow(10, attemptNumber));
                }
            }
            // A stream that is already invalidated at open (e.g. the watched
            // collection was dropped after startAtOperationTime) legitimately
            // returns its final events with cursor id 0; consumers handle closed
            // cursors, so this is not an error.

            const cursorKey = `cst-${_nextCursorKey++}`;
            const cursorInfo = {
                pipeline,
                collName,
                doNotModifyInPassthroughs,
                aggregateOptions,
            };
            if (querySettings) {
                cursorInfo.querySettings = querySettings;
            }
            _cursorData.set(cursorKey, cursorInfo);

            // Register the cursor for cleanup before running any validation or feature probe, so
            // that a failure cannot leak it. Pass the original response to DBCommandCursor: it
            // needs the hidden '_mongo' property to associate the cursor with the node that ran
            // the command, and spreading the response would drop that non-enumerable property.
            // DBCommandCursor reverses 'firstBatch' in place, so restore it afterwards to keep
            // wire order for consumers (getNextDocFromCursor reads the batch front-to-back).
            const firstBatch = [...res.cursor.firstBatch];
            _allCursors.push(new DBCommandCursor(_db, res));
            res.cursor.firstBatch = firstBatch;

            // Decide once, when the cursor is opened, whether the end-of-transaction ordering
            // checks apply to it, and cache the result for the lifetime of the cursor. The feature
            // probe inspects every node of the fixture, so the cheap pipeline checks come first: a
            // stream that does not opt into end-of-transaction events must never trigger the probe.
            cursorInfo.verifyEndOfTransactionOrdering =
                _usesShowEndOfTransaction(pipeline) &&
                pipelinePreservesEndOfTransactionMetadata(pipeline) &&
                _canVerifyEndOfTransactionOrdering();
            // The commit-timestamp check is independent of the ordering check: it runs whenever
            // the stream exposes the field ('showCommitTimestamp') and the pipeline preserves it,
            // regardless of whether the stream opted into end-of-transaction events.
            cursorInfo.verifyCommitTimestamp =
                _usesShowCommitTimestamp(pipeline) &&
                pipelinePreservesCommitTimestampMetadata(pipeline);

            const returnedCursor = {
                ...res.cursor,
                _changeStreamVersion: res._changeStreamVersion,
                _changeStreamTestCursorKey: cursorKey,
            };
            updateResumeToken(returnedCursor, firstBatch);
            return returnedCursor;
        });
    };

    /**
     * Returns a change stream cursor that listens for every change in the cluster. Assumes that the
     * ChangeStreamTest has been created on the 'admin' db, and will assert if not. It uses the
     * 'aggregateOptions' if provided and saves the cursor so that it can be cleaned up later.
     */
    self.startWatchingAllChangesForCluster = function (
        aggregateOptions,
        changeStreamOptions = {},
        querySettings,
    ) {
        assert.eq(_db.getName(), "admin");
        return self.startWatchingChanges({
            pipeline: [
                {$changeStream: Object.assign({allChangesForCluster: true}, changeStreamOptions)},
            ],
            collection: 1,
            aggregateOptions,
            querySettings,
        });
    };

    /**
     * Restarts the change stream and modify 'cursor' by replacing it's contents thus updating it's
     * cursor ID.
     */
    self.restartChangeStream = function (cursor) {
        const cursorId = String(cursor.id);
        const cursorInfo = _cursorData.get(_cursorKeyFor(cursor));
        if (!cursorInfo || !cursorInfo.resumeToken) {
            throw new Error("Cannot resume change stream - no resume token available for cursor");
        }

        const logProgress = (msg, data) => {
            jsTest.log.info(msg, Object.assign({oldCursorId: cursorId, cursorInfo}, data));
        };

        logProgress("ChangeStreamTest.restartChangeStream: restarting change stream", {
            resumeToken: cursorInfo.resumeToken,
        });
        const pipeline = addResumeToken(cursorInfo.pipeline, cursorInfo.resumeToken);

        const params = {
            pipeline,
            collection: cursorInfo.collName,
            aggregateOptions: Object.merge(cursorInfo.aggregateOptions || {}, {
                cursor: {batchSize: 0},
            }),
            doNotModifyInPassthroughs: cursorInfo.doNotModifyInPassthroughs,
        };
        if (cursorInfo.querySettings) {
            params.querySettings = cursorInfo.querySettings;
        }
        const newCursor = self.startWatchingChanges(params);
        Object.assign(cursor, newCursor);

        // 'startWatchingChanges' installs a fresh cursorInfo for the new cursor. Carry over the
        // end-of-transaction validation state from the cursor being replaced, otherwise an event
        // observed after the restart could bypass the ordering and commit-timestamp checks.
        const newCursorInfo = _cursorData.get(_cursorKeyFor(newCursor));
        assert(newCursorInfo, "Missing cursor info for restarted change stream", {
            newCursorId: String(newCursor.id),
            newCursorKey: _cursorKeyFor(newCursor),
        });
        _copyEndOfTransactionState(cursorInfo, newCursorInfo);

        logProgress("ChangeStreamTest.restartChangeStream: restart complete", {
            newCursorId: String(cursor.id),
        });
        assert.neq(
            String(cursor.id),
            cursorId,
            `Expected cursor ID to change after restart but got the same ID: ${cursorId}. ` +
                `This may indicate the server reused the cursor ID or Object.assign failed to ` +
                `update cursor.id.`,
        );
        return newCursor;
    };

    /**
     * Returns the resume token for the most recent batch returned by the change stream cursor. Throws an error if there is no resume token available for the cursor.
     */
    self.getResumeToken = function (cursor) {
        const cursorInfo = _cursorData.get(_cursorKeyFor(cursor));
        if (!cursorInfo || !cursorInfo.resumeToken) {
            throw new Error("Cannot get resume token - no resume token available for cursor");
        }
        return cursorInfo.resumeToken;
    };

    /**
     * Issues a 'getMore' on the provided cursor and returns the cursor returned. The getMore can be
     * interrupted with a ResumableChangeStreamError. We restart the changeStream pipeline and retry
     * getMore 3 times.
     *
     * @param {Object} cursor - The change stream cursor.
     * @param {number|null} [batchSize=1] - The getMore batch size. Pass null to omit it
     *     and use the server default; any other caller keeps the historical one-event
     *     getMore.
     */
    self.getNextBatch = function (cursor, batchSize = 1) {
        // A closed cursor has nothing more to fetch: an invalidated stream can
        // deliver its final events in the initial batch with cursor id 0, and
        // issuing a getMore on it would error.
        if (cursor.id == 0) {
            return cursor;
        }

        const maxRetries = 3;

        for (let attemptNumber = 1; attemptNumber <= maxRetries; attemptNumber++) {
            const collName = getCollectionNameFromFullNamespace(cursor.ns);
            const logProgress = (msg, data) => {
                jsTest.log.info(
                    msg,
                    Object.assign(
                        {
                            attempt: attemptNumber,
                            cursorId: cursor.id,
                            collection: collName,
                        },
                        data,
                    ),
                );
            };

            logProgress("ChangeStreamTest.getNextBatch: sending getMore", {});
            try {
                const getMoreCmd = {getMore: cursor.id, collection: collName};
                if (batchSize !== null) {
                    getMoreCmd.batchSize = batchSize;
                }
                const res = assert.commandWorked(_db.runCommand(getMoreCmd));
                // Update in-place to preserve the reference chain so that
                // the caller's cursor object always holds the latest cursor ID.
                delete cursor.firstBatch;
                delete cursor.nextBatch;
                Object.assign(cursor, res.cursor);
                updateResumeToken(cursor, getBatchFromCursorDocument(cursor));
                return cursor;
            } catch (e) {
                logProgress("ChangeStreamTest.getNextBatch: getMore failed", {
                    code: e.code,
                    error: e.message,
                });
                if (attemptNumber === maxRetries || !_isRetryableError(e)) {
                    throw e;
                }
                try {
                    self.restartChangeStream(cursor);
                } catch (restartError) {
                    // Restarting the stream can itself fail while the underlying condition that
                    // made the getMore retryable (e.g. the cluster being unavailable) is still in
                    // effect. Looping back would retry the getMore against the same (possibly
                    // already-disposed) cursor, which can throw an unlabeled CursorNotFound and
                    // mask the original, correctly-labeled error. Throw the original instead.
                    logProgress("ChangeStreamTest.getNextBatch: restart failed", {
                        code: restartError.code,
                        error: restartError.message,
                    });
                    throw e;
                }
            }
        }
        throw new Error("Failed to get next batch after retries");
    };

    /**
     * Returns the next batch of documents from the cursor. This encapsulates logic for checking
     * if it's the first batch or another batch afterwards.
     */
    function getBatchFromCursorDocument(cursor) {
        return cursor.nextBatch === undefined ? cursor.firstBatch : cursor.nextBatch;
    }

    /**
     * Returns the next consumed document from a cursor or returns null if there wasn't one.
     * This does not issue any getMores, instead relying off the batch inside 'cursor'.
     */
    function getNextDocFromCursor(cursor) {
        let nextBatch = getBatchFromCursorDocument(cursor);
        if (nextBatch.length === 0) {
            return null;
        }

        // Consume one event and keep the remainder of the batch: a batch may hold
        // several events (server-default aggregate/getMore batch sizes).
        const event = nextBatch[0];
        delete cursor.firstBatch;
        cursor.nextBatch = nextBatch.slice(1);

        return event;
    }

    /**
     * One NON-blocking step over the change stream cursor: consume the cursor's pending
     * batch if it holds an event, otherwise issue one getMore (batchSize 1) and consume
     * from it. Returns the event, or null when neither yielded one. This is the single
     * building block shared by getNextChanges() (which wraps it in assert.soon for the
     * blocking read paths) and by the FSM reader's drain modes (empty batch ⇒ nothing
     * left to read).
     *
     * @param {Object} cursor - The change stream cursor.
     * @param {Object} [options]
     * @param {boolean} [options.blocking=true] - Poll until an event arrives or the
     *     cursor is closed server-side. When false, issues at most one getMore and
     *     returns null when neither the pending batch nor that getMore yielded an
     *     event.
     * @returns {Object|null} The change event, or null when the cursor is idle
     *     (non-blocking) or was closed (either mode; check `cursor.id`).
     */
    self.getNextChange = function (cursor, {blocking = true, batchSize = 1} = {}) {
        let event = getNextDocFromCursor(cursor);
        if (event !== null) {
            return event;
        }

        if (!blocking) {
            self.getNextBatch(cursor, batchSize);
            return getNextDocFromCursor(cursor);
        }

        // Live but idle: keep polling. A closed cursor (id 0) ends the wait.
        assert.soon(
            () => {
                self.getNextBatch(cursor, batchSize);
                event = getNextDocFromCursor(cursor);
                return event !== null || cursor.id == 0;
            },
            () => "timed out waiting for another result from the change stream",
        );
        return event;
    };

    self.getNextChanges = function (cursor, numChanges, skipFirst) {
        let changes = [];

        // Since the first change may be on the original cursor, we need to check for that
        // change on the cursor before we move the cursor forward. With skipFirst, the
        // caller wants the event from the next getMore: replace any pending batch so it
        // is ignored (ChangeStreamTest.getOneChange()'s contract).
        if (skipFirst) {
            self.getNextBatch(cursor);
        }

        for (let i = 0; i < numChanges; i++) {
            changes[i] = self.getNextChange(cursor);
            // A cursor closed by an invalidation may still deliver its final events
            // (e.g. an invalidate in the initial batch with id 0). Only a closed cursor
            // that yields no event is the error: exhaustion before the requested count.
            assert(
                changes[i] !== null,
                () =>
                    "Cursor has been closed unexpectedly. Observed change stream events: " +
                    tojsonMaybeTruncate(changes),
            );
        }
        return changes;
    };

    /**
     * Asserts that the last observed change was the change we expect to see. This also asserts
     * that if we do not expect the cursor to be invalidated, that we do not see the cursor
     * invalidated. Omits the observed change's resume token and cluster time from the comparison,
     * unless the expected change explicitly lists an '_id' or 'clusterTime' field to compare
     * against.
     */
    function assertChangeIsExpected(
        expectedChanges,
        numChangesSeen,
        observedChanges,
        expectInvalidate,
    ) {
        if (expectedChanges) {
            assertChangeStreamEventEq(
                observedChanges[numChangesSeen],
                expectedChanges[numChangesSeen],
                eventModifier,
            );
        } else if (!expectInvalidate) {
            assert(
                !isInvalidated(observedChanges[numChangesSeen]),
                "Change was invalidated when it should not have been. Number of changes seen: " +
                    numChangesSeen +
                    ", observed changes: " +
                    tojsonMaybeTruncate(observedChanges) +
                    ", expected changes: " +
                    tojsonMaybeTruncate(expectedChanges),
            );
        }
    }

    /**
     * Iterates through the change stream and asserts that the next changes are the expected ones.
     * This can be provided with either an expected size or a list of expected changes.
     * If 'expectInvalidate' is provided, then it will expect the change stream to be invalidated
     * at the end. The caller is still expected to provide an invalidate entry in 'expectedChanges'.
     *
     * Returns a list of the changes seen.
     */
    self.assertNextChangesEqual = function ({
        cursor,
        expectedChanges,
        expectedNumChanges,
        expectInvalidate,
        skipFirstBatch,
        ignoreOrder,
    }) {
        expectInvalidate = expectInvalidate || false;
        skipFirstBatch = skipFirstBatch || false;

        // Assert that the expected length matches the length of the expected batch.
        if (expectedChanges !== undefined && expectedNumChanges !== undefined) {
            assert.eq(
                expectedChanges.length,
                expectedNumChanges,
                "Expected change's size must match expected number of changes",
            );
        }

        // Convert 'expectedChanges' to an array, even if it contains just a single element.
        if (expectedChanges !== undefined && !(expectedChanges instanceof Array)) {
            let arrayVersion = new Array();
            arrayVersion.push(expectedChanges);
            expectedChanges = arrayVersion;
        }

        // Set the expected number of changes based on the size of the expected change list.
        if (expectedNumChanges === undefined) {
            assert.neq(expectedChanges, undefined);
            expectedNumChanges = expectedChanges.length;
        }

        let changes = self.getNextChanges(cursor, expectedNumChanges, skipFirstBatch);
        if (ignoreOrder) {
            const lengthMismatchErrMsg = () =>
                "Change stream event count mismatch (order ignored). " +
                `Expected ${expectedNumChanges} event(s), observed ${changes.length}. ` +
                `Expected events: ${tojsonMaybeTruncate(expectedChanges)}. ` +
                `Observed events: ${tojsonMaybeTruncate(changes)}.`;
            assert.eq(changes.length, expectedNumChanges, lengthMismatchErrMsg);
            for (let i = 0; i < changes.length; i++) {
                const itemMismatchErrMsg = () =>
                    "Change stream event mismatch (order ignored). " +
                    `No expected event matched observed event at index ${i}. ` +
                    `Observed event: ${tojsonMaybeTruncate(changes[i])}. ` +
                    `Expected events: ${tojsonMaybeTruncate(expectedChanges)}. ` +
                    `Observed events: ${tojsonMaybeTruncate(changes)}.`;
                assert(
                    expectedChanges.some((expectedChange) => {
                        return isChangeStreamEventEq(changes[i], expectedChange, eventModifier);
                    }),
                    itemMismatchErrMsg,
                );
            }
        } else {
            for (let i = 0; i < changes.length; i++) {
                assertChangeIsExpected(expectedChanges, i, changes, expectInvalidate);
            }
        }

        // If we expect invalidation, the final change should have operation type "invalidate".
        if (expectInvalidate) {
            assert(
                isInvalidated(changes[changes.length - 1]),
                "Last change was not invalidated when it was expected: " +
                    tojsonMaybeTruncate(changes),
            );

            // We make sure that the next batch kills the cursor after an invalidation entry.
            let finalCursor = self.getNextBatch(cursor);
            assert.eq(
                finalCursor.id,
                0,
                "Final cursor was not killed: " + tojsonMaybeTruncate(finalCursor),
            );
        }

        return changes;
    };

    /**
     * Equivalent to the free-standing assertInvalidateOp() for a ChangeStreamTest cursor.
     * Asserts that the given opType triggers an invalidate entry depending on the type of change
     * stream ('cursor' must already have been drained up to the invalidating event):
     *     - single collection streams: drop, rename, and dropDatabase.
     *     - whole DB streams: dropDatabase.
     *     - whole cluster streams: none.
     * Returns the invalidate document if there was one, or null otherwise.
     */
    self.assertInvalidateOp = function ({cursor, opType}) {
        if (
            !isChangeStreamPassthrough() ||
            (changeStreamPassthroughType() == ChangeStreamWatchMode.kDb && opType == "dropDatabase")
        ) {
            const changes = self.assertNextChangesEqual({
                cursor,
                expectedChanges: [{operationType: "invalidate"}],
                expectInvalidate: true,
            });
            return changes[0];
        }
        return null;
    };

    /**
     * Iterates through the change stream and asserts that the next changes are the expected ones.
     * The order of the change events from the cursor relative to their order in the list of
     * expected changes is ignored, however.
     *
     * Returns a list of the changes seen.
     */
    self.assertNextChangesEqualUnordered = function ({
        cursor,
        expectedChanges,
        expectedNumChanges,
        expectInvalidate,
        skipFirstBatch,
    }) {
        return self.assertNextChangesEqual({
            cursor: cursor,
            expectedChanges: expectedChanges,
            expectedNumChanges: expectedNumChanges,
            expectInvalidate: expectInvalidate,
            skipFirstBatch: skipFirstBatch,
            ignoreOrder: true,
        });
    };

    /**
     * Iterates through the change stream and asserts that the next changes are the expected ones.
     *
     * The method enforces a strict order of events for replica set deployments. In sharded
     * clusters, due to the possibility of interleaved events across shards, the order is not
     * strictly enforced, allowing for flexibility in the sequence of events.
     */
    self.assertNextChangesEqualWithDeploymentAwareness = function (...args) {
        const assertEqualFunc = FixtureHelpers.isMongos(db)
            ? self.assertNextChangesEqualUnordered
            : self.assertNextChangesEqual;
        return assertEqualFunc(...args);
    };

    /**
     * Retrieves the next batch in the change stream and confirms that it is empty.
     */
    self.assertNoChange = function (cursor) {
        cursor = self.getNextBatch(cursor);
        assert.eq(
            0,
            cursor.nextBatch.length,
            () => "Cursor had changes: " + tojsonMaybeTruncate(cursor),
            {cursor},
        );
        return cursor;
    };

    /**
     * Gets the next document in the change stream. This always executes a 'getMore' first.
     * If the current batch has a document in it, that one will be ignored.
     */
    self.getOneChange = function (cursor, expectInvalidate = false) {
        const changes = self.getNextChanges(cursor, 1, true);

        if (expectInvalidate) {
            assert(
                isInvalidated(changes[changes.length - 1]),
                "Last change was not invalidated when it was expected: " +
                    tojsonMaybeTruncate(changes),
            );

            // We make sure that the next batch kills the cursor after an invalidation entry.
            let finalCursor = self.getNextBatch(cursor);
            assert.eq(
                finalCursor.id,
                0,
                "Final cursor was not killed: " + tojsonMaybeTruncate(finalCursor),
            );
        }

        return changes[0];
    };

    /**
     * Kills all outstanding cursors.
     */
    self.cleanUp = function () {
        _allCursors.closeAll();
    };

    /**
     * Returns the document to be used for the value of a $changeStream stage, given a watchMode
     * of type ChangeStreamWatchMode and optional resumeAfter value. Any 'extraOptions' (e.g.
     * {fullDocument: "updateLookup"}) are merged in; the watchMode-derived and resumeAfter fields
     * take precedence over them.
     */
    self.getChangeStreamStage = function (
        watchMode,
        resumeAfter,
        startAtOperationTime,
        extraOptions = {},
    ) {
        if (resumeAfter && startAtOperationTime) {
            throw new Error("cannot use both resumeAfter and startAtOperationTime");
        }

        const changeStreamDoc = {...extraOptions};
        if (resumeAfter) {
            changeStreamDoc.resumeAfter = resumeAfter;
        }
        if (startAtOperationTime) {
            changeStreamDoc.startAtOperationTime = startAtOperationTime;
        }

        if (watchMode == ChangeStreamWatchMode.kCluster) {
            changeStreamDoc.allChangesForCluster = true;
        }
        return changeStreamDoc;
    };

    /**
     * Create a change stream of the given watch mode (see ChangeStreamWatchMode) on the given
     * collection. Will resume from a given point if resumeAfter is specified. Any 'options' are
     * merged into the $changeStream stage (e.g. {fullDocument: "updateLookup"}).
     */
    self.getChangeStream = function ({
        watchMode,
        coll,
        resumeAfter,
        startAtOperationTime,
        batchSize = 0,
        options = {},
    }) {
        return self.startWatchingChanges({
            pipeline: [
                {
                    $changeStream: self.getChangeStreamStage(
                        watchMode,
                        resumeAfter,
                        startAtOperationTime,
                        options,
                    ),
                },
            ],
            collection: watchMode == ChangeStreamWatchMode.kCollection ? coll : 1,
            // Use a default batch size of 0 to prevent any notifications from being returned in the first
            // batch. These would be ignored by ChangeStreamTest.getOneChange().
            aggregateOptions: {cursor: {batchSize}},
        });
    };

    /**
     * Asserts that the change stream cursor given by 'cursor' returns at least one 'dropType'
     * notification before returning the next notification given by 'expectedNext'. If running in a
     * sharded passthrough suite, the expectation is to receive a 'dropType' notification from each
     * shard that has at least one chunk. If the change stream is watching the single collection,
     * then the first drop will invalidate the stream.
     *
     * Returns an array of documents which includes all drop events consumed and the expected change
     * itself.
     */
    self.consumeDropUpTo = function ({cursor, dropType, expectedNext, expectInvalidate}) {
        expectInvalidate = expectInvalidate || false;

        let results = [];
        let change = self.getOneChange(cursor, expectInvalidate);
        while (change.operationType == dropType) {
            results.push(change);
            change = self.getOneChange(cursor, expectInvalidate);
        }
        results.push(change);
        assertChangeIsExpected([expectedNext], 0, [change], expectInvalidate);

        return results;
    };

    /**
     * Asserts that the notifications from the change stream cursor include 0 or more 'drop'
     * notifications followed by a 'dropDatabase' notification.
     *
     * Returns the list of notifications.
     */
    self.assertDatabaseDrop = function ({cursor, db}) {
        return self.consumeDropUpTo({
            cursor: cursor,
            dropType: "drop",
            expectedNext: {operationType: "dropDatabase", ns: {db: db.getName()}},
        });
    };
}

export function withChangeStreamTest(db, fn, options) {
    const cst = new ChangeStreamTest(db, options);
    try {
        return fn(cst);
    } finally {
        cst.cleanUp();
    }
}

/**
 * Asserts that the given pipeline will eventually return an error with the provided code, either in
 * the initial aggregate, or a subsequent getMore. Throws an exception if there are any results from
 * running the pipeline, or if it doesn't throw an error within the window of assert.soon(). If
 * 'doNotModifyInPassthroughs' is 'true' and the test is running in a $changeStream upconversion
 * passthrough, then this stream will not be modified and will run as though no passthrough were
 * active.
 * The optional `validateExceptionDetails` can be used to verify a caught exception with code equal
 * to `expectedCode` in more detail. If set, it is expected to be a callback function that receives
 * the caught exception.
 */
ChangeStreamTest.assertChangeStreamThrowsCode = function assertChangeStreamThrowsCode({
    db,
    collName,
    pipeline,
    expectedCode,
    validateExceptionDetails,
    doNotModifyInPassthroughs,
}) {
    try {
        runInFixture(() => {
            // Run a passthrough-aware initial 'aggregate' command to open the change stream.
            const res = assert.commandWorked(
                runCommandChangeStreamPassthroughAware(
                    db,
                    {aggregate: collName, pipeline: pipeline, cursor: {batchSize: 1}},
                    doNotModifyInPassthroughs,
                ),
            );

            // Create a cursor using the command response, and begin issuing getMores. We expect
            // csCursor.hasNext() to throw the expected code before assert.soon() times out.
            const csCursor = new DBCommandCursor(db, res, 1);
            assert.soon(() => csCursor.hasNext());
            assert(false, `Unexpected result from cursor: ${tojsonMaybeTruncate(csCursor.next())}`);
        });
    } catch (error) {
        assert.eq(
            error.code,
            expectedCode,
            `Caught unexpected error: ${tojsonMaybeTruncate(error)}`,
        );
        if (typeof validateExceptionDetails === "function") {
            validateExceptionDetails(error);
        }
        return true;
    }
    assert(false, "expected this to be unreachable");
};

/**
 * Static method for determining which database to run the change stream aggregation on based on
 * the watchMode.
 */
ChangeStreamTest.getDBForChangeStream = function (watchMode, dbObj) {
    if (watchMode == ChangeStreamWatchMode.kCluster) {
        return dbObj.getSiblingDB("admin");
    }
    return dbObj;
};

/**
 * A set of functions to help validate the behaviour of $changeStreams for a given namespace.
 */
export function assertChangeStreamNssBehaviour(dbName, collName = "test", options, assertFunc) {
    const testDb = db.getSiblingDB(dbName);
    options = options || {};
    return runInFixture(() => {
        const res = testDb.runCommand(
            Object.assign({aggregate: collName, pipeline: [{$changeStream: options}], cursor: {}}),
        );
        return assertFunc(res);
    });
}

export function assertValidChangeStreamNss(dbName, collName = "test", options) {
    const res = assertChangeStreamNssBehaviour(dbName, collName, options, assert.commandWorked);
    assert.commandWorked(
        db.getSiblingDB(dbName).runCommand({
            killCursors: collName == 1 ? "$cmd.aggregate" : collName,
            cursors: [res.cursor.id],
        }),
    );
}

export function assertInvalidChangeStreamNss(dbName, collName = "test", options) {
    assertChangeStreamNssBehaviour(dbName, collName, options, (res) =>
        assert.commandFailedWithCode(res, [ErrorCodes.InvalidNamespace, ErrorCodes.InvalidOptions]),
    );
}

export const kPreImagesCollectionDatabase = "config";
export const kPreImagesCollectionName = "system.preimages";

/**
 * Asserts that 'changeStreamPreAndPostImages' collection option is present and is enabled for
 * collection.
 */
export function assertChangeStreamPreAndPostImagesCollectionOptionIsEnabled(db, collName) {
    const collectionInfos = db.getCollectionInfos({name: collName});
    assert(
        collectionInfos.length === 1 &&
            collectionInfos[0].hasOwnProperty("options") &&
            collectionInfos[0].options.hasOwnProperty("changeStreamPreAndPostImages") &&
            collectionInfos[0].options["changeStreamPreAndPostImages"]["enabled"] === true,
        collectionInfos,
    );
}

/**
 * Asserts that 'changeStreamPreAndPostImages' collection option is absent in the collection.
 */
export function assertChangeStreamPreAndPostImagesCollectionOptionIsAbsent(db, collName) {
    const collectionInfos = db.getCollectionInfos({name: collName});
    assert(!collectionInfos[0].options.hasOwnProperty("changeStreamPreAndPostImages"));
}

export function getPreImagesCollection(connection) {
    return connection.getDB(kPreImagesCollectionDatabase).getCollection(kPreImagesCollectionName);
}

// Returns the pre-images written while performing the write operations.
export function preImagesForOps(db, writeOps) {
    const preImagesColl = getPreImagesCollection(db.getMongo());
    const preImagesCollSortSpec = {"_id.ts": 1, "_id.applyOpsIndex": 1};

    // Determine the id of the last pre-image document written to be able to determine the pre-image
    // documents written by 'writeOps()'. The pre-image purging job may concurrently remove some
    // pre-image documents while this function is executing.
    const preImageIdsBefore = preImagesColl
        .find({}, {})
        .sort(preImagesCollSortSpec)
        .allowDiskUse()
        .toArray();
    const lastPreImageId =
        preImageIdsBefore.length > 0
            ? preImageIdsBefore[preImageIdsBefore.length - 1]._id
            : undefined;

    // Perform the write operations.
    writeOps();

    // Return only newly written pre-images.
    const preImageFilter = lastPreImageId ? {"_id.ts": {$gt: lastPreImageId.ts}} : {};
    const result = preImagesColl
        .find(preImageFilter)
        .sort(preImagesCollSortSpec)
        .allowDiskUse()
        .toArray();

    // Verify that the result is correct by checking if the last pre-image still exists. However, if
    // no pre-image document existed before 'writeOps()' invocation, the result may be incorrect.
    assert(
        lastPreImageId === undefined || preImagesColl.find({_id: lastPreImageId}).itcount() == 1,
        "Last pre-image document has been removed by the pre-image purging job.",
    );
    return result;
}

/**
 * Returns documents from the pre-images collection from 'connection' ordered by _id.ts,
 * _id.applyOpsIndex ascending.
 */
export function getPreImages(connection) {
    return getPreImagesCollection(connection)
        .find()
        .sort({"_id.ts": 1, "_id.applyOpsIndex": 1})
        .allowDiskUse()
        .toArray();
}

export function findPreImagesCollectionDescriptions(db) {
    return db.getSiblingDB(kPreImagesCollectionDatabase).runCommand("listCollections", {
        filter: {name: kPreImagesCollectionName},
    });
}

/**
 * Asserts that pre-images collection is absent in configDB.
 */
export function assertPreImagesCollectionIsAbsent(db) {
    const result = findPreImagesCollectionDescriptions(db);
    assert.eq(result.cursor.firstBatch.length, 0);
}

/**
 * Asserts that pre-images collection is created in the configDB and has clustered index on _id.
 */
export function assertPreImagesCollectionExists(db) {
    const collectionInfos = findPreImagesCollectionDescriptions(db);
    assert.eq(collectionInfos.cursor.firstBatch.length, 1, collectionInfos);
    const preImagesCollectionDescription = collectionInfos.cursor.firstBatch[0];
    assert.eq(preImagesCollectionDescription.name, "system.preimages");

    // Verifies that the pre-images collection is clustered by _id.
    assert(
        preImagesCollectionDescription.hasOwnProperty("options"),
        preImagesCollectionDescription,
    );
    assert(
        preImagesCollectionDescription.options.hasOwnProperty("clusteredIndex"),
        preImagesCollectionDescription,
    );
    const clusteredIndexDescription = preImagesCollectionDescription.options.clusteredIndex;
    assert(clusteredIndexDescription, preImagesCollectionDescription);
}

/**
 * Cross-checks the content of the pre-image document 'preImage' against the associated oplog entry.
 */
export function assertValidChangeStreamPreImageDocument(preImage, db) {
    function assertChangeStreamPreImageDocumentMatchesOplogEntry(oplogEntry, preImage, wallTime) {
        // Pre-images documents are recorded only for update and delete commands.
        assert.contains(oplogEntry.op, ["u", "d"], oplogEntry);
        assert.eq(preImage._id.nsUUID, oplogEntry.ui, oplogEntry);
        assert.eq(preImage.operationTime, wallTime, oplogEntry);
        if (oplogEntry.hasOwnProperty("o2")) {
            assert.eq(preImage.preImage._id, oplogEntry.o2._id, oplogEntry);
        }
    }
    const oplogEntryCursor = db.oplog.rs.find({ts: preImage._id.ts});
    assert(oplogEntryCursor.hasNext());
    const oplogEntry = oplogEntryCursor.next();
    if (oplogEntry.o.hasOwnProperty("applyOps")) {
        const applyOpsOplogEntry = oplogEntry;
        assert.lt(preImage._id.applyOpsIndex, applyOpsOplogEntry.o.applyOps.length);
        const applyOpsEntry = applyOpsOplogEntry.o.applyOps[preImage._id.applyOpsIndex.toNumber()];
        assertChangeStreamPreImageDocumentMatchesOplogEntry(
            applyOpsEntry,
            preImage,
            applyOpsOplogEntry.wall,
        );
    } else {
        assert.eq(
            preImage._id.applyOpsIndex,
            0,
            "applyOpsIndex value greater than 0 not expected for non-applyOps oplog entries",
        );
        assertChangeStreamPreImageDocumentMatchesOplogEntry(oplogEntry, preImage, oplogEntry.wall);
    }
}

/**
 * Returns the highest $clusterTime (including its signature) known to 'db's connection or to any
 * router behind it, or undefined if none is known. With a multi-router fixture every individual
 * router is queried, since a mongos that served none of the test's traffic may hold a cluster
 * time different from the one known to 'db'. Otherwise only 'db's own connection is queried.
 *
 * Before querying, each router is gossiped 'oldMaxClusterTime', or 'db's cluster time if it is
 * not given, so the routers' clocks are advanced as a side effect and none of them is left behind
 * that time. 'oldMaxClusterTime' must be a $clusterTime previously returned by this cluster, e.g.
 * by an earlier call to this function: a forged or far-future time is rejected or permanently
 * advances the cluster clock.
 *
 * In transaction passthroughs, callers must first commit any transaction the override left open
 * on the test's session; see advanceClusterTime().
 */
export function maxRouterClusterTime(db, oldMaxClusterTime) {
    // Temporarily disable mongos pinning so the individual router connections behind the
    // multi-router proxy are reachable; with pinning active the proxy only exposes the pinned
    // router. The returned connections are plain Mongo objects, unaffected by pinning.
    const dbConnection = db.getMongo();
    let newMaxClusterTime = dbConnection.getClusterTime();
    let gossipClusterTime = oldMaxClusterTime ?? newMaxClusterTime;
    const pinnedBefore = TestData.pinToSingleMongos;
    TestData.pinToSingleMongos = false;
    let otherConns;
    try {
        otherConns = dbConnection.isMultiRouter ? dbConnection._mongoConnections : [dbConnection];
        for (const otherConn of otherConns) {
            if (gossipClusterTime) {
                otherConn.advanceClusterTime(gossipClusterTime);
            }
            const {$clusterTime} = assert.commandWorked(otherConn.adminCommand({ping: 1}));
            if (
                $clusterTime &&
                (!newMaxClusterTime ||
                    timestampCmp($clusterTime.clusterTime, newMaxClusterTime.clusterTime) > 0)
            ) {
                newMaxClusterTime = $clusterTime;
            }
        }
    } finally {
        TestData.pinToSingleMongos = pinnedBefore;
    }
    return newMaxClusterTime;
}

/**
 * Advance the cluster time on all primary nodes of the test fixture, even if the periodic no-op
 * writer is disabled, so that a change stream opened afterwards on any router does not wait for a
 * shard whose oplog lags behind the router's cluster time.
 *
 * Writes a no-op directly to every shard primary, timestamped strictly after the highest cluster
 * time known to 'db' or to any router, then gossips that time to every router without writing
 * through them. This covers multi-router fixtures, where a mongos that served none of the
 * preceding traffic may hold a cluster time different from the one known to 'db'.
 *
 * If 'includeConfigShard' is true, the config server replica set is written to as well, which is
 * needed when it is a dedicated (non-config-shard) config server. In config-shard mode the config
 * server is already one of the shards, so it then receives a second, harmless no-op.
 *
 * Returns the highest $clusterTime held by any router after the gossip, or undefined if no cluster
 * time is known.
 */
export function advanceClusterTime(db, includeConfigShard = false) {
    const msg =
        "Advancing oplog time before waiting for changestream. See SERVER-131399 for motivation";

    // In transaction passthroughs the override may have left a transaction open on the test's
    // session. Commit it now via a non-transactional command on that session: the commands below
    // run on other sessions, and the override would otherwise try to commit the open transaction
    // with the wrong lsid and fail with "transaction that was not started".
    assert.commandWorked(db.adminCommand({ping: 1}));
    const replSets = FixtureHelpers.getAllReplicas(db, includeConfigShard);
    const maxClusterTime = maxRouterClusterTime(db);

    // Write a no-op directly to every replica set. 'getAllReplicas()' constructs fresh connections
    // that have not observed any cluster time, so gossip 'maxClusterTime' explicitly: the receiving
    // node advances its clock before writing, which places the no-op strictly above
    // 'maxClusterTime'.
    for (const replSet of replSets) {
        assert.soon(() => {
            try {
                const primary = replSet.getPrimary();
                if (maxClusterTime) {
                    primary.advanceClusterTime(maxClusterTime);
                }
                assert.commandWorked(primary.adminCommand({appendOplogNote: 1, data: {msg}}));
                return true;
            } catch (e) {
                if (isStepdownError(e)) {
                    return false;
                }
                throw e;
            }
        }, "timed out waiting to advance cluster time on a replica set primary");
    }

    // Gossip 'maxClusterTime' to every router without writing: any command carrying a newer
    // $clusterTime advances the router's clock. Every oplog is now beyond that time, so a change
    // stream opened on any router starts at a point all shards have reached.
    return maxRouterClusterTime(db, maxClusterTime);
}

export function forcePlacementHistoryInit(st, nss) {
    let initTime;
    assert.soon(() => {
        try {
            const configPrimary = st.configRS.getPrimary();
            const hello = configPrimary.adminCommand({hello: 1});
            assert.commandWorked(hello);
            initTime = hello.$clusterTime.clusterTime;
            const res = configPrimary.adminCommand({
                _configsvrGetHistoricalPlacement: nss,
                at: initTime,
                ignoreRemovedShards: false,
                checkIfPointInTimeIsInFuture: false,
            });
            if (!res.ok && isStepdownError(res)) {
                return false;
            }
            assert.commandWorked(res);
            return configPrimary.getDB("config").placementHistory.countDocuments({nss: ""}) > 0;
        } catch (e) {
            if (isStepdownError(e)) {
                return false;
            }
            throw e;
        }
    }, "timed out waiting for placement history initialization");
    return initTime;
}

export function getBackfillFloorAfterPlacementHistoryInit(st, db, nss) {
    const initTime = forcePlacementHistoryInit(st, nss);
    const backfillFrom = advanceClusterTime(db, true).clusterTime;
    assert.gte(
        bsonWoCompare(backfillFrom, initTime),
        0,
        "backfill floor must be at or after placement history initialization",
        {backfillFrom, initTime},
    );
    return backfillFrom;
}

/**
 * Returns the current cluster time by issuing a 'hello' command to the server and extracting
 * the cluster time from it.
 *
 * WARNING: Do not use this as a change stream 'startAtOperationTime'. The value comes only from
 * the router behind 'db', so with multiple routers it can differ from the clock of the router that
 * later serves the stream. It can also be ahead of a shard's oplog, for example with a dedicated
 * config server or when the periodic no-op writer is disabled. In those cases the stream can stall
 * waiting for the lagging shard, or skip events written with an earlier cluster time. Use
 * advanceClusterTime() instead: it moves every replica set primary past a common time, gossips that
 * time to all routers, and returns a time that every oplog has reached.
 */
export function getClusterTime(db) {
    return db.hello().$clusterTime.clusterTime;
}

/**
 * Returns the configsvr's currently-known configTime (the applied opTime ts on the configsvr
 * primary).
 */
export function getConfigTime(st) {
    return st.configRS.getPrimary().adminCommand({replSetGetStatus: 1}).optimes.appliedOpTime.ts;
}

/**
 * Returns the next cluster time by incrementing the 'inc' field of the provided 'clusterTime'.
 */
export function getNextClusterTime(clusterTime) {
    const UINT32_MAX = 0xffffffff;

    const t = clusterTime.getTime();
    const i = clusterTime.getInc();
    if (i === UINT32_MAX) {
        if (t === UINT32_MAX) {
            throw new Error("clusterTime overflow: cannot advance Timestamp any further");
        }

        // Move to the next second and reset increment.
        return new Timestamp(t + 1, 0);
    }

    return new Timestamp(t, i + 1);
}

/**
 * Records and returns the current time, and waits for the cluster time to advance past it. This
 * ensures that any change stream opened with startAtOperationTime equal to the recorded time will
 * have its cluster time observed by the change stream's initialization logic, and thus will not be
 * considered a future cluster time.
 * Requires a config server, thus can only be used in sharded cluster tests. Also requires the
 * no-op oplog writer to be running, as it relies on the cluster time frequently advancing.
 */
export function waitForClusterTime(db, conn) {
    const currentTime = getNextClusterTime(getClusterTime(db));

    // Wait until the current cluster time on the config server passes the initially recorded
    // cluster time, so that the placement history is actually able to respond for that time.
    assert.soon(() => {
        // Return values of the API are:
        // - OK: 0
        // - NotAvailable: 1
        // - FutureClusterTime: 2
        const res = conn.configRS.getPrimary().getDB("admin").runCommand({
            _configsvrGetHistoricalPlacement: "",
            at: currentTime,
            targetWholeCluster: true,
            ignoreRemovedShards: false,
            checkIfPointInTimeIsInFuture: true,
        });
        // The command can fail transiently while the config server primary is stepping down (e.g.
        // NotWritablePrimary), in which case the response has no 'historicalPlacement' field. Retry
        // instead of dereferencing a missing field.
        return res.historicalPlacement && res.historicalPlacement.status == 0;
    }, "Timed out waiting for cluster time to pass current time");

    return currentTime;
}

/**
 * Distributes collection data across multiple shards by splitting and moving chunks.
 *
 * @param {Object} db - The database object to execute admin commands on
 * @param {Object} collection - The collection to distribute data for
 * @param {Object} distributionConfig - Configuration object for data distribution
 * @param {*} distributionConfig.middle - The split point for creating initial chunks
 * @param {Array<Object>} distributionConfig.chunks - Array of chunk configurations to move
 * @param {*} distributionConfig.chunks[].find - Query to identify the chunk to move
 * @param {string} distributionConfig.chunks[].to - Target shard name to move the chunk to
 */
export function distributeCollectionDataOverShards(db, collection, distributionConfig) {
    assert.commandWorked(
        db.adminCommand({
            split: collection.getFullName(),
            middle: distributionConfig.middle,
        }),
    );
    for (const chunkConfig of distributionConfig.chunks) {
        assert.commandWorked(
            db.adminCommand({
                moveChunk: collection.getFullName(),
                find: chunkConfig.find,
                to: chunkConfig.to,
                _waitForDelete: true,
            }),
        );
    }
}

/**
 * If the balancer is not running, starts the balancer, executes the callback and stops the balancer
 * again. If the balancer is already running, simply executes the callback.
 */
export function withBalancerEnabled(conn, cb) {
    const balancerStatus = assert.commandWorked(
        conn.adminCommand({
            balancerStatus: 1,
        }),
    );
    if (balancerStatus.mode == "full") {
        // If the balancer is already enabled, just run the callback.
        return cb();
    } else {
        // If the balancer is not enabled, start it, run the callback, and then stop it again.
        assert.commandWorked(conn.adminCommand({balancerStart: 1}));
        try {
            return cb();
        } finally {
            assert.commandWorked(conn.adminCommand({balancerStop: 1}));
        }
    }
}

/**
 * Starts a session on 'conn', runs the callback with the started session, and always ends the
 * session afterwards. Returns the value returned by the callback.
 *
 * @param {Mongo} conn - The connection on which to start the session.
 * @param {Function} cb - Callback invoked with the started session; its return value is returned
 *     by this function.
 * @param {object} [options] - Optional session options passed through to 'conn.startSession()'
 *     (e.g. '{causalConsistency: false}').
 * @returns {*} - The value returned by 'cb'.
 */
export function withSession(conn, cb, options = {}) {
    const session = conn.startSession(options);
    try {
        return cb(session);
    } finally {
        session.endSession();
    }
}

/**
 * Starts a background thread that inserts one document with '_id: txnId' into 'coll' on each of the
 * two given databases (one per shard) and commits with two-phase commit. Combined with the
 * 'hangBeforeCommitingTxn' fail point on one shard, this makes the transaction's commit span
 * straddle the point at which a change stream is opened.
 *
 * @param {string} host - The mongos host to connect to.
 * @param {string} dbA - The database pinned to the first shard.
 * @param {string} dbB - The database pinned to the second shard.
 * @param {string} coll - The collection name to insert into on both databases.
 * @param {object} [options]
 * @param {number} [options.txnId=42] - The '_id' inserted into both collections.
 * @returns {Thread} - The started thread; join it to wait for the commit to complete.
 */
export function startCommitSpanTransaction(host, dbA, dbB, coll, {txnId = 42} = {}) {
    const txnThread = new Thread(
        function (host, dbA, dbB, coll, txnId, withSession) {
            withSession(
                new Mongo(host),
                (session) => {
                    session.startTransaction({
                        readConcern: {level: "snapshot"},
                        writeConcern: {w: "majority"},
                    });
                    for (const dbName of [dbA, dbB]) {
                        assert.commandWorked(
                            session.getDatabase(dbName).getCollection(coll).insertOne({_id: txnId}),
                        );
                    }
                    assert.commandWorked(session.commitTransaction_forTesting());
                },
                {causalConsistency: false},
            );
        },
        host,
        dbA,
        dbB,
        coll,
        txnId,
        withSession,
    );
    txnThread.start();
    return txnThread;
}

/**
 * Helper function to add a new ReplSetTest shard into the cluster.
 */
export function addShardToCluster(st, shardName, numNodes, rsNodeOptions) {
    const replTest = new ReplSetTest({
        name: shardName,
        nodes: numNodes,
        nodeOptions: rsNodeOptions,
    });
    replTest.startSet({shardsvr: ""});
    replTest.initiate();
    assert.commandWorked(st.s.adminCommand({addShard: replTest.getURL(), name: shardName}));
    return replTest;
}

/**
 * Removes the specified shard from the cluster (starting the balancer for the removal and stopping
 * it afterwards).
 * 'st' must be a ShardingTest instance.
 */
export function removeShardFromCluster(st, shardName, before) {
    withBalancerEnabled(st.s, () => {
        if (before) {
            before();
        }
        // The server does NOT relocate databases or unsharded collections off a
        // draining shard on its own — the removeshard response says so explicitly:
        // "you need to call moveCollection for collectionsToMove and afterwards
        // movePrimary for the dbsToMove". The FSM keeps creating databases and
        // unsplittable collections while the drain runs, so service those lists in
        // the loop; res.state == "completed" then guarantees the shard hosts
        // nothing.
        assert.soon(() => {
            const res = assert.commandWorked(st.s.adminCommand({removeshard: shardName}));
            if (res.state === "completed") {
                return true;
            }

            const otherShards = st.s
                .getDB("config")
                .shards.find({_id: {$ne: shardName}})
                .toArray();
            assert.gt(otherShards.length, 0, "no shard left to receive the drained data");
            // Deterministic target: any surviving shard is an equally valid drain destination.
            // (Random.randInt here would throw in tests that never seed the shell RNG.)
            const target = otherShards[0]._id;

            for (const dbName of res.dbsToMove ?? []) {
                assert.commandWorked(st.s.adminCommand({movePrimary: dbName, to: target}));
            }
            for (const nss of res.collectionsToMove ?? []) {
                assert.commandWorked(st.s.adminCommand({moveCollection: nss, toShard: target}));
            }
            return false;
        });
    });
}

/**
 * Build a $currentOp filter that selects cursors originating from a command with the given comment.
 */
export function cursorCommentFilter(comment) {
    return {"cursor.originatingCommand.comment": comment};
}

/**
 * Lists idle cursors via $currentOp. Works with both mongos adminDB (for data shard cursors)
 * and a direct config server connection (for config cursors not visible through mongos).
 *
 * When called against mongos, uses idleConnections:true to see data shard cursors.
 * When called against a config server with localOps:true, sees config-local cursors.
 *
 * @param {DB} adminDB - The admin database to query (mongos or direct config server)
 * @param {Object} filter - Additional $match filter for selecting specific cursors
 * @param {Object} opts - $currentOp options override (default: {idleConnections: true})
 */
export function listIdleCursors(adminDB, filter = {}, opts = {idleConnections: true}) {
    return adminDB
        .aggregate([
            {$currentOp: Object.assign({idleCursors: true, allUsers: true}, opts)},
            {$match: {type: "idleCursor"}},
            {$match: filter},
        ])
        .toArray();
}

/**
 * Assert that open idle cursors exist on exactly the expected data shards and optionally on the
 * config server.
 * @param {ShardingTest} st - The sharding test fixture
 * @param {Array<string>} expectedDataShards - Expected shard names (data shards only)
 * @param {boolean} expectedConfigCursor - Whether a config server cursor is expected
 * @param {Object} filter - Filter to select specific cursors (e.g., by comment)
 */
export function assertOpenCursors(st, expectedDataShards, expectedConfigCursor, filter = {}) {
    const adminDB = st.s.getDB("admin");
    const configAdminDB = st.configRS.getPrimary().getDB("admin");

    assert.soonNoExcept(
        () => {
            // Query all open cursors matching the filter via mongos.
            const dataShardCursors = listIdleCursors(adminDB, filter);
            jsTest.log.debug("Open shard cursors", {dataShardCursors});
            const shardsWithOpenCursors = dataShardCursors.map((cursor) => cursor.shard);

            // In config shard mode, the config server is also a data shard (named "config").
            // Cursors on it are reported as regular data shard cursors via mongos. When the
            // caller expects a config cursor, attribute any "config" entry to it and strip
            // it out before comparing against 'expectedDataShards'.
            const isConfigShard = jsTestOptions().configShard;
            const shouldRemoveConfigShardFromDataShardList = !isConfigShard || expectedConfigCursor;
            const dataShardsWithOpenCursors = shouldRemoveConfigShardFromDataShardList
                ? shardsWithOpenCursors.filter((shard) => shard !== "config")
                : shardsWithOpenCursors;
            assert.sameMembers(
                expectedDataShards,
                dataShardsWithOpenCursors,
                `Expected ${expectedDataShards} but got ${dataShardsWithOpenCursors}`,
            );

            // With a dedicated config server, check for config cursors directly via
            // localOps since they don't appear in the mongos $currentOp results.
            if (!isConfigShard) {
                const configCursors = listIdleCursors(configAdminDB, filter, {localOps: true});
                jsTest.log.debug("Open config cursors", {configCursors});
                const configMatch = expectedConfigCursor
                    ? configCursors.length > 0
                    : configCursors.length == 0;
                return configMatch;
            } else {
                // In config-shard mode the config server is one of the data shards. When the
                // caller expects a config cursor, verify "config" was in the data-shard cursor
                // list reported by mongos before we stripped it out for the sameMembers check.
                if (expectedConfigCursor && !shardsWithOpenCursors.includes("config")) {
                    return false;
                }
            }
            return true;
        },
        () => {
            const dataCursors = listIdleCursors(adminDB, filter);
            const configCursorCount = listIdleCursors(configAdminDB, filter, {
                localOps: true,
            }).length;
            return (
                `Expected data cursors on ${tojsononeline(expectedDataShards)}, ` +
                `Actual data shards: ${tojsononeline(dataCursors.map((c) => c.shard))}, ` +
                `Expected config cursor: ${expectedConfigCursor}. ` +
                `Actual config cursors: ${configCursorCount}`
            );
        },
    );
}

// LOGV2 IDs for v2 shard targeter whitebox assertions.
export const V2TargeterLogCodes = Object.freeze({
    kTopologyHandlerStageStateTransition: 10657506,
    kShardTargeterDbPresentPlacementNotAvailableSwitchToV1: 12321700,
    kShardTargeterDbAbsentPlacementNotAvailableSwitchToV1: 12321703,
    kClusterShardTargeterPlacementNotAvailableSwitchToV1: 12321704,
    kCollOrDbPlacementRefresh: 10922912,
    kCollOrDbShardTargeterInitStrictMode: 11600500,
    kCollOrDbShardTargeterStartChangeStreamSegment: 10922905,
    kCollOrDbDbAbsentEventHandling: 12013809,
    kCollectionHandleMoveChunk: 10917004,
    kClusterShardTargeterInitStrictMode: 11138104,
    kClusterShardTargeterStartChangeStreamSegment: 11138108,
    kClusterSetEventHandler: 11138113,
    kClusterPlacementRefresh: 11138117,
});

// LOGV2 id of the router's "Built pipeline command for data shard" message, emitted at query
// verbosity 3 when the v2 topology stage builds the command for a data shard.
export const kBuiltShardCommandLogId = 10657554;

// LOGV2 id of the router's "Built pipeline for config server" message, emitted at query verbosity
// 3 when the v2 topology stage builds a command for the config server.
export const kBuiltConfigServerPipelineLogId = 10657551;

/**
 * Returns the 'attr' object of every "Built pipeline command for data shard" log entry on 'conn'
 * since 'logOffset'. The router logs the command it builds for each data shard at query verbosity
 * 3, which lets a test inspect the resume token and oplog scan start the router used for a shard.
 */
export function shardCommandAttrsSince(conn, logOffset) {
    return logEntriesSince(conn, logOffset, kBuiltShardCommandLogId).map((entry) => entry.attr);
}

export function configServerPipelineAttrsSince(conn, logOffset) {
    return logEntriesSince(conn, logOffset, kBuiltConfigServerPipelineLogId).map(
        (entry) => entry.attr,
    );
}

/**
 * Returns the oplog scan start (the 'ts' lower bound of the oplog match) of the change stream
 * pipeline described by a "Built pipeline command for data shard" or "Built pipeline for config
 * server" log entry's 'attr'.
 */
export function oplogScanStart(attr) {
    const pipeline = attr.cmdObj ? attr.cmdObj.pipeline : attr.pipeline;
    const oplogMatch = pipeline[0]["$_internalChangeStreamOplogMatch"];
    for (const clause of oplogMatch.filter.$and) {
        if (clause.ts && clause.ts.$gte) {
            return Timestamp(clause.ts.$gte.$timestamp.t, clause.ts.$gte.$timestamp.i);
        }
    }
    assert(false, "could not find the oplog scan start in the shard command", {attr});
}

function tryParseJson(line) {
    try {
        return JSON.parse(line);
    } catch (e) {
        return null;
    }
}

/**
 * Returns the parsed log entries with LOGV2 id 'logId' on 'conn' since 'logOffset'. Lines that are
 * not valid JSON are skipped.
 */
function logEntriesSince(conn, logOffset, logId) {
    return checkLog
        .getGlobalLog(conn)
        .slice(logOffset)
        .map(tryParseJson)
        .filter((entry) => entry !== null && entry.id === logId);
}

/**
 * Capture logs from `conn` while repeatedly calling `fn`, polling until all `expectedCodes`
 * appear in order. When `expectedCodes` is empty, `fn` is called once with no polling.
 *
 * After all codes are found, optional per-code assertion callbacks in `codeAssertionFnMap`
 * are invoked with the matching entry's `attr`. Not every code needs a callback.
 *
 * @param {Mongo} conn - The connection whose logs to capture
 * @param {Array<number>} expectedCodes - LOGV2 IDs expected in order (empty = call fn once)
 * @param {Function} fn - The function to execute (called once or polled repeatedly)
 * @param {Object} [codeAssertionFnMap] - Optional map of {code: (attr) => {...}} callbacks
 */
export function awaitLogMessageCodes(conn, expectedCodes, fn, codeAssertionFnMap = {}) {
    const offsetBefore = checkLog.getGlobalLog(conn).length;
    let logs = [];

    assert.soon(
        () => {
            fn();
            logs = checkLog
                .getGlobalLog(conn)
                .slice(offsetBefore)
                .map(tryParseJson)
                .filter((e) => e !== null);
            let matchIdx = 0;
            for (const entry of logs) {
                if (matchIdx < expectedCodes.length && entry.id === expectedCodes[matchIdx]) {
                    matchIdx++;
                }
            }
            return matchIdx === expectedCodes.length;
        },
        () => {
            let matchIdx = 0;
            for (const entry of logs) {
                if (matchIdx < expectedCodes.length && entry.id === expectedCodes[matchIdx]) {
                    matchIdx++;
                }
            }
            const missing = expectedCodes.slice(matchIdx);
            return `Timed out waiting for log codes ${tojsononeline(missing)} in ${logs.length} entries`;
        },
    );
    const matchedLogAttrs = {};
    for (const log of logs) {
        if (expectedCodes.includes(log.id) && !(log.id in matchedLogAttrs)) {
            matchedLogAttrs[log.id] = log.attr || {};
        }
    }
    for (const [code, assertFn] of Object.entries(codeAssertionFnMap)) {
        const numCode = Number(code);
        assert(numCode in matchedLogAttrs, `Code ${code} not found in captured logs`);
        assertFn(matchedLogAttrs[numCode]);
    }
}

/**
 * Returns all state transitions of the 'ChangeStreamHandleTopologyChangeV2Stage' stage logged on
 * `conn` since log offset `offsetBefore`.
 */
function collectV2StageStateTransitions(conn, logOffset) {
    return logEntriesSince(
        conn,
        logOffset,
        V2TargeterLogCodes.kTopologyHandlerStageStateTransition,
    ).map((entry) => ({from: entry.attr.previous, to: entry.attr.new}));
}

/**
 * Asserts that no transition *from* `state` appears in the logs on `conn` since `offsetBefore`.
 */
export function assertNoV2StageStateTransitionFrom(conn, offsetBefore, state) {
    const transitions = collectV2StageStateTransitions(conn, offsetBefore);
    assert(
        !transitions.some((t) => t.from === state),
        `Expected no transition from state '${state}', found: ${tojsononeline(transitions)}`,
    );
}

/**
 * Polls `fn` until the logs on `conn` contain a subsequence of
 * 'ChangeStreamHandleTopologyChangeV2Stage' state transitions that matches every element of
 * `expectedTransitions` (each `{from: string, to: string}`) in order.
 * Interleaved unrelated transitions are tolerated via subsequence matching.
 */
export function awaitV2StageStateTransitions(conn, logOffset, expectedTransitions, fn) {
    assert.soon(
        () => {
            fn();
            const observed = collectV2StageStateTransitions(conn, logOffset);
            let idx = 0;
            for (const t of observed) {
                if (
                    idx < expectedTransitions.length &&
                    t.from === expectedTransitions[idx].from &&
                    t.to === expectedTransitions[idx].to
                ) {
                    idx++;
                }
            }
            return idx === expectedTransitions.length;
        },
        () =>
            `Timed out waiting for transitions ${tojsononeline(expectedTransitions)}, ` +
            `observed: ${tojsononeline(collectV2StageStateTransitions(conn, logOffset))}`,
    );
}

/**
 * Assert that data in the shards is distributed according to the given expected counts.
 * @param {DB} db - The database
 * @param {Collection} coll - The collection
 * @param {Array<[Mongo, number]>} expectedCounts - Array of [shardConn, expectedDocCount] pairs
 */
export function assertCollDataDistribution(db, coll, expectedCounts) {
    for (const [shardConn, expectedCount] of expectedCounts) {
        assert.soon(
            () => {
                const docs = shardConn.getDB(db.getName())[coll.getName()].find().toArray();
                return expectedCount == docs.length;
            },
            "Expected " + expectedCount + " documents on " + shardConn,
        );
    }
}

/**
 * Distributes the given collection according to the given configuration and checks the expected
 * number of documents per shard match the ones given in distributionConfig.expectedCounts.
 */
export function ensureShardDistribution(db, coll, distributionConfig) {
    distributeCollectionDataOverShards(db, coll, distributionConfig);
    assertCollDataDistribution(db, coll, distributionConfig.expectedCounts);
}

/**
 * Runs `fn` once (typically consuming change events that trigger a post-image lookup) and reports,
 * per node, where the lookup ran. Returns a map of node -> observation:
 *   - localReadCount: legacy local-read log (id 5837600) scoped to `comment`. Omit `comment` to skip.
 *   - indexOpsDelta: {indexName: $indexStats accesses.ops delta across `fn`}, i.e. which index the
 *     lookup used.
 *   - isRunningOptimizedUpdateLookup: whether *this node* runs the optimized local updateLookup.
 *     Checked per node, not once globally, since in a multiversion cluster each node's binary (and
 *     therefore its updateLookup behavior) can differ.
 */
export function observePostImageLookup({nodes, ns, comment, fn}) {
    const opsBefore = nodes.map((node) => indexAccessOpsByName(node.getCollection(ns)));
    fn();
    return new Map(
        nodes.map((node, i) => {
            const opsAfter = indexAccessOpsByName(node.getCollection(ns));
            const indexOpsDelta = Object.fromEntries(
                Object.keys(opsAfter).map((indexName) => {
                    return [indexName, opsAfter[indexName] - (opsBefore[i][indexName] || 0)];
                }),
            );
            return [
                node,
                {
                    localReadCount:
                        comment === undefined ? undefined : getLocalReadCount(node, ns, comment),
                    indexOpsDelta: indexOpsDelta,
                    isRunningOptimizedUpdateLookup: FeatureFlagUtil.isPresentAndEnabled(
                        node.getDB("admin"),
                        "ChangeStreamOptimizedUpdateLookup",
                    ),
                },
            ];
        }),
    );
}

/** Helper class to hold cursors and close them all at once. */
export class CursorList {
    constructor() {
        this._cursors = [];
    }

    // Adds one or more cursors to the list and returns the first cursor.
    push(firstCursor, ...additionalCursors) {
        this._cursors.push(firstCursor, ...additionalCursors);
        return firstCursor;
    }

    pop() {
        return this._cursors.pop();
    }

    length() {
        return this._cursors.length;
    }

    // Closes all closable cursors in the list and empties the list.
    closeAll() {
        for (const cursor of this._cursors) {
            if (cursor instanceof DBCommandCursor && !cursor.isClosed()) {
                cursor.close();
            }
        }
    }
}

/**
 * Returns true if the end-of-transaction change stream feature is enabled, i.e. its feature
 * flag is enabled on all nodes of the fixture.
 */
export function isEndOfTransactionFlagEnabled(db) {
    const kFlagName = "featureFlagEndOfTransactionChangeEventSynthesis";
    return FeatureFlagUtil.isPresentAndEnabledOnAllNodes(db, kFlagName);
}

/**
 * Returns true if the "showEndOfTransaction" change stream option is available. This is
 * currently the case only in master, so all multiversion tests are excluded.
 * TODO SERVER-137680: Remove the multiversion exclusion.
 */
export function isShowEndOfTransactionChangeStreamOptionAvailable() {
    return !isMultiversion;
}

/**
 * Returns true if the end-of-transaction change stream feature is usable, i.e. its feature
 * flag is enabled on all nodes of the fixture and the test is not running in a sharded
 * passthrough suite that implicitly enables v1 change streams.
 */
export function isEndOfTransactionUsable(db) {
    if (!isShowEndOfTransactionChangeStreamOptionAvailable()) {
        return false;
    }
    if (!isEndOfTransactionFlagEnabled(db)) {
        return false;
    }
    return !FixtureHelpers.isMongos(db) || !TestData.implicitChangeStreamV1;
}

/**
 * Defines a mochalite test case that runs only if the end-of-transaction change stream feature is
 * usable (see 'isEndOfTransactionUsable'). Otherwise the test is skipped.
 *
 * 'db' identifies the cluster to check. It may be a database object, or a function returning one,
 * which is useful when the connection is only established by a 'before' hook and is therefore not
 * available when the test case is registered.
 *
 * @example
 *   itWhenEndOfTransactionIsUsable(db, "emits an endOfTransaction event", function () {
 *       // test body
 *   });
 */
export function itWhenEndOfTransactionIsUsable(db, name, block) {
    it(name, function () {
        const resolvedDb = typeof db === "function" ? db() : db;
        if (!isEndOfTransactionUsable(resolvedDb)) {
            jsTest.log.info("Skipping test: end-of-transaction change streams are not usable", {
                name,
            });
            return;
        }
        return block.call(this);
    });
}

/**
 * Defines a mochalite test case skipped in multiversion suites, where a binary predating the
 * feature under test may be present. Prefer this over excluding the whole test file, which would
 * also drop the coverage of cases that do run on the older binary.
 */
export function itNotInMultiversion(name, block) {
    it(name, function () {
        if (isMultiversion) {
            jsTest.log.info("Skipping test case in multiversion", {name});
            return;
        }
        return block.call(this);
    });
}

/**
 * Defines a mochalite test case skipped when 'conn' is a mongos. Prefer this over excluding the
 * whole test file, so direct-to-mongod passthroughs keep their coverage of the same cases.
 */
export function itOnMongod(conn, name, block) {
    it(name, function () {
        if (FixtureHelpers.isMongos(conn)) {
            jsTest.log.info("Skipping test case against mongos", {name});
            return;
        }
        return block.call(this);
    });
}
