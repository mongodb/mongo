/**
 * ChangeStreamReader module for reading change stream events in tests.
 *
 * Responsibilities:
 * - Opens a change stream (collection, database, or cluster scope) according to config.
 * - Reads events in either v1 or v2 format.
 * - Supports four reading modes: continuous, fetch-one-and-resume, and drain
 *   variants of each (read until no more events are available).
 * - Writes each event via the Connector interface into a dedicated collection.
 * - Signals completion via Connector.notifyDone(instanceName).
 */
import {Connector} from "jstests/libs/util/change_stream/change_stream_connector.js";
import {
    ChangeStreamTest,
    ChangeStreamWatchMode,
    isEndOfTransactionUsable,
    isInvalidated,
    resumeTokensEqual,
} from "jstests/libs/query/change_stream_util.js";
import {Thread} from "jstests/libs/parallelTester.js";
import {DedupCommandEventTracker} from "jstests/libs/util/change_stream/change_stream_reader_dedup.js";

/**
 * Best-effort cursor cleanup. The server kills cursors after invalidate, so
 * killCursors may fail with "cursor not found" — that's expected and benign.
 */
function tryCleanUp(cst, instanceName) {
    if (!cst) {
        return;
    }
    try {
        cst.cleanUp();
    } catch (e) {
        jsTest.log.debug("ChangeStreamReader cleanUp failed (benign)", {
            instanceName,
            error: e.message,
        });
    }
}

/**
 * Consecutive empty polls after which a drain reader concludes the stream is
 * idle and stops. A single empty poll is not proof of quiescence on a sharded
 * stream: the router merges shard cursors and can return an empty batch while
 * committed events are still being merged.
 */
const kMaxConsecutiveEmptyPolls = 3;

/**
 * Per-connection cache of the end-of-transaction usability check. The check inspects every node
 * of the fixture (one connection each), and a reader can re-open its cursor on the same
 * connection many times — so re-running the check per open multiplies the topology scan. The
 * feature flag is startup-only and not FCV-gated, so the result cannot change while the
 * connection lives and caching it is safe. This assumes nodes added to the fixture later are
 * started with the same parameters.
 */
const _eotUsableByConn = new WeakMap();

function getOrSet(map, key, compute) {
    let value = map.get(key);
    if (value === undefined) {
        value = compute();
        map.set(key, value);
    }
    return value;
}

/**
 * Reading mode constants.
 */
const ChangeStreamReadingMode = {
    kContinuous: "continuous",
    kFetchOneAndResume: "fetchOneAndResume",
    kFetchOneAndResumeFromPbrt: "fetchOneAndResumeFromPbrt",
    kReadUntilDone: "readUntilDone",
    kFetchOneAndResumeUntilDone: "fetchOneAndResumeUntilDone",
};

/**
 * ChangeStreamReader class for reading and recording change stream events.
 */
class ChangeStreamReader {
    /** Default batch size for cursor getMore operations. */

    /** All threads spawned by run(), must be joined before shell exit. */
    static _threads = [];

    /**
     * Spawn the reader in a background Thread.
     *
     * The config object is serialized to BSON and passed to the thread, which
     * creates its own Mongo connection and runs the reader logic. Callers
     * synchronize via Connector.waitForDone(conn, config.instanceName).
     *
     * Threads are tracked internally -- call joinAll() before test teardown.
     *
     * @param {Mongo} conn - MongoDB connection (host is extracted for the thread).
     * @param {Object} config - BSON-serializable configuration (see _execute for fields).
     */
    static run(conn, config) {
        const host = conn.host;
        const thread = new Thread(
            async function (host, config) {
                const {ChangeStreamReader} = await import(
                    "jstests/libs/util/change_stream/change_stream_reader.js"
                );
                const {Connector} = await import(
                    "jstests/libs/util/change_stream/change_stream_connector.js"
                );
                const conn = new Mongo(host);
                try {
                    ChangeStreamReader._execute(conn, config);
                } catch (e) {
                    jsTest.log.info("ChangeStreamReader thread FAILED", {
                        instanceName: config.instanceName,
                        error: e.toString(),
                        stack: e.stack,
                    });
                    Connector.notifyDone(conn, config.instanceName);
                    throw e;
                }
            },
            host,
            config,
        );
        thread.start();
        ChangeStreamReader._threads.push(thread);
    }

    /**
     * Spawn a single background Thread that processes a list of configs sequentially,
     * reusing one Mongo connection and one module import for the whole batch.
     *
     * This amortizes the fixed per-thread cost (module import + connection setup, which
     * dominates short reads) across every config in the batch. Each config still opens its
     * own change stream cursor and notifies completion independently, so callers synchronize
     * per config via Connector.waitForDone(conn, config.instanceName) exactly as with run().
     *
     * A failure in one config is logged and its completion is still signaled (so waiters do
     * not hang), then the remaining configs are processed; the first error is rethrown at the
     * end so joinAll() still reports the thread as failed.
     *
     * @param {Mongo} conn - MongoDB connection (host is extracted for the thread).
     * @param {Array<Object>} configs - Non-empty list of BSON-serializable configs (see _execute).
     */
    static runBatch(conn, configs) {
        assert(configs.length > 0, "ChangeStreamReader.runBatch requires at least one config");
        const host = conn.host;
        const thread = new Thread(
            async function (host, configs) {
                const {ChangeStreamReader} = await import(
                    "jstests/libs/util/change_stream/change_stream_reader.js"
                );
                const {Connector} = await import(
                    "jstests/libs/util/change_stream/change_stream_connector.js"
                );
                const conn = new Mongo(host);
                let firstError = null;
                for (const config of configs) {
                    try {
                        ChangeStreamReader._execute(conn, config);
                    } catch (e) {
                        jsTest.log.info("ChangeStreamReader thread FAILED", {
                            instanceName: config.instanceName,
                            error: e.toString(),
                            stack: e.stack,
                        });
                        // Signal completion for this config so waiters do not hang, then keep
                        // going so one failed resume point does not mask the others.
                        try {
                            Connector.notifyDone(conn, config.instanceName);
                        } catch (notifyError) {
                            jsTest.log.info(
                                "ChangeStreamReader thread: failed to signal completion",
                                {
                                    instanceName: config.instanceName,
                                    error: notifyError.toString(),
                                },
                            );
                        }
                        if (firstError === null) {
                            firstError = e;
                        }
                    }
                }
                if (firstError !== null) {
                    throw firstError;
                }
            },
            host,
            configs,
        );
        thread.start();
        ChangeStreamReader._threads.push(thread);
    }

    /**
     * Join all threads spawned by run()/runBatch().
     * Must be called before the test exits to avoid shell abort (SIGABRT).
     * Safe to call multiple times -- clears the list after joining.
     */
    static joinAll() {
        const threads = ChangeStreamReader._threads;
        ChangeStreamReader._threads = [];
        const errors = [];
        for (const t of threads) {
            try {
                t.join();
            } catch (e) {
                errors.push(e);
            }
        }
        if (errors.length > 0) {
            jsTest.log.error("ChangeStreamReader threads failed", {errors});
            throw new Error(
                `${errors.length} ChangeStreamReader thread(s) failed: ${errors.map((e) => e.toString()).join("; ")}`,
            );
        }
    }

    /**
     * Internal entry point called by run() via the background Thread.
     *
     * @param {Mongo} conn - MongoDB connection.
     * @param {Object} config - Configuration object containing:
     *   - instanceName: Name of the reader instance (used as collection name for storing events).
     *   - watchMode: ChangeStreamWatchMode value (kCollection, kDb, or kCluster).
     *   - dbName: Database name (required for Collection and Database types).
     *   - collName: Collection name (required for Collection type).
     *   - numberOfEventsToRead: Number of events to read before stopping.
     *   - readingMode: ChangeStreamReadingMode value. Default: Continuous.
     *   - showExpandedEvents: Optional boolean to show expanded events (default: true).
     *   - showSystemEvents: Optional boolean to show system events (default: false).
     *   - batchSize: Optional cursor batch size for getMore operations (default: 1).
     *   - excludeOperationTypes: Optional array of operation types to filter out at the
     *       pipeline level (e.g., ["createIndexes", "dropIndexes"]). Use this for tests
     *       that don't want to deal with unpredictable per-shard event counts.
     *   - startAtClusterTime: Optional Timestamp to start at (reconstructed after
     *       thread boundary crossing).
     *   - dedupSeedKeys: Optional dedup keys seen before `startAtClusterTime` for a
     *       mid-stream reader.
     * @private
     */
    static _execute(conn, config) {
        // Timestamp loses its BSON type when crossing thread boundaries.
        if (config.startAtClusterTime && !(config.startAtClusterTime instanceof Timestamp)) {
            const ts = config.startAtClusterTime;
            config.startAtClusterTime = new Timestamp(ts.t, ts.i);
        }
        // Reader state shared by all read paths. The dedup tracker is created once and is
        // always on: a duplicate command (DDL) event is a server-retry artifact, never a
        // legitimate expected event. All raw events enter the reader through _nextEvent().
        const st = {
            conn,
            cfg: config,
            dedup: new DedupCommandEventTracker(config.dedupSeedKeys),
            cst: null,
            cursor: null,
            resumeToken: null,
            useStartAfter: false,
        };
        switch (config.readingMode) {
            case ChangeStreamReadingMode.kContinuous:
                ChangeStreamReader._readContinuous(st);
                break;
            case ChangeStreamReadingMode.kFetchOneAndResume:
                ChangeStreamReader._readFetchOneAndResume(st);
                break;
            case ChangeStreamReadingMode.kFetchOneAndResumeFromPbrt:
                ChangeStreamReader._readFetchOneAndResume(st, /*resumeFromPbrt=*/ true);
                break;
            case ChangeStreamReadingMode.kReadUntilDone:
                ChangeStreamReader._drainEvents(st, false);
                break;
            case ChangeStreamReadingMode.kFetchOneAndResumeUntilDone:
                ChangeStreamReader._drainEvents(st, true);
                break;
            default:
                throw new Error(`Unknown change stream reading mode: ${config.readingMode}`);
        }

        Connector.notifyDone(conn, config.instanceName);
    }

    /**
     * Open a change stream using ChangeStreamTest utility.
     * @param {Mongo} conn - MongoDB connection.
     * @param {Object} config - Configuration object.
     * @param {Object|null} resumeToken - Resume token to continue from.
     * @param {boolean} useStartAfter - Use startAfter instead of resumeAfter (required after invalidate).
     * @private
     */
    static _openChangeStream(conn, config, resumeToken = null, useStartAfter = false) {
        const db =
            config.watchMode === ChangeStreamWatchMode.kCluster
                ? conn.getDB("admin")
                : conn.getDB(config.dbName);

        const endOfTransactionUsable = config.showEndOfTransaction
            ? getOrSet(_eotUsableByConn, conn, () => isEndOfTransactionUsable(db))
            : undefined;
        const cst = new ChangeStreamTest(db, {endOfTransactionUsable});

        const changeStreamSpec = {
            showExpandedEvents: config.showExpandedEvents ?? true,
            ...(config.showSystemEvents ? {showSystemEvents: true} : {}),
        };
        if (config.version) {
            changeStreamSpec.version = config.version;
        }
        if (config.ignoreRemovedShards) {
            changeStreamSpec.ignoreRemovedShards = true;
        }
        if (config.watchMode === ChangeStreamWatchMode.kCluster) {
            changeStreamSpec.allChangesForCluster = true;
        }
        // Use startAfter for invalidate tokens, resumeAfter for normal tokens.
        if (resumeToken) {
            if (useStartAfter) {
                changeStreamSpec.startAfter = resumeToken;
            } else {
                changeStreamSpec.resumeAfter = resumeToken;
            }
        } else if (config.startAtClusterTime) {
            changeStreamSpec.startAtOperationTime = config.startAtClusterTime;
        }
        if (config.showEndOfTransaction) {
            assert(
                endOfTransactionUsable,
                "showEndOfTransaction requires end-of-transaction support on this topology/binary",
            );
            changeStreamSpec.showEndOfTransaction = config.showEndOfTransaction;
        }

        const pipeline = [{$changeStream: changeStreamSpec}];

        // For cluster-wide change streams, filter out events from control database.
        // Database-level streams don't need this since they only watch the test database.
        if (config.watchMode === ChangeStreamWatchMode.kCluster) {
            pipeline.push({$match: {"ns.db": {$ne: Connector.controlDatabase}}});
        }

        // Filter out specified operation types at the pipeline level if requested.
        // This avoids unpredictable per-shard event counts in multi-shard clusters.
        if (config.excludeOperationTypes && config.excludeOperationTypes.length > 0) {
            pipeline.push({$match: {operationType: {$nin: config.excludeOperationTypes}}});
        }

        // TODO SERVER-107688: drop leaked tmp.renameCollection events from cross-DB renames.
        // Remove once the server marks those internal writes fromMigrate.
        if (config.watchMode === ChangeStreamWatchMode.kCluster) {
            pipeline.push({$match: {"ns.coll": {$not: /^tmp[A-Za-z0-9]+\.renameCollection$/}}});
        }

        const cursorOptions = {};
        if (config.batchSize !== undefined) {
            cursorOptions.batchSize = config.batchSize;
        }

        const watchOptions = {
            pipeline: pipeline,
            collection:
                config.watchMode === ChangeStreamWatchMode.kCollection ? config.collName : 1,
            aggregateOptions: {cursor: cursorOptions},
        };

        const cursor = cst.startWatchingChanges(watchOptions);
        return {cst, cursor};
    }

    static kFCVRetryableErrors = [
        ErrorCodes.QueryPlanKilled,
        ErrorCodes.ConflictingOperationInProgress,
        ErrorCodes.Interrupted,
    ];

    /**
     * Validate and record a change event. Shared by all reading modes.
     *
     * A duplicate (collapsed) event is NOT recorded, but it is still classified, so a
     * duplicate invalidate flows through the caller's cursor-cleanup/reopen handling
     * exactly like a recorded one: the server closes the cursor after delivering it,
     * whether or not the reader records it.
     *
     * @returns {boolean} Whether the event was recorded.
     */
    static _processEvent(st, changeEvent, count) {
        assert(changeEvent, `Expected change event at index ${count}, but got none`);
        assert(changeEvent._id, `Change event at index ${count} missing _id (resume token)`);

        jsTest.log.debug("ChangeStreamReader Read event", {
            instanceName: st.cfg.instanceName,
            eventIndex: count + 1,
            total: st.cfg.numberOfEventsToRead,
            operationType: changeEvent.operationType,
        });

        // Only record the events that should not be skipped.
        if (st.dedup.shouldSkip(changeEvent)) {
            return false;
        }

        // cursorClosed is true for invalidate events (server closes cursor after invalidate).
        Connector.writeChangeEvent(st.conn, st.cfg.instanceName, {
            changeEvent,
            cursorClosed: isInvalidated(changeEvent),
        });
        return true;
    }

    /**
     * Clean up the current cursor server-side (best effort) and reset the reader's
     * cursor state, so the next poll reopens from the resume token.
     *
     * @param {Object} st - Reader state (see _execute).
     * @private
     */
    static _closeCursor(st) {
        tryCleanUp(st.cst, st.cfg.instanceName);
        st.cst = null;
        st.cursor = null;
    }

    /**
     * The single entry point through which raw change events enter the reader.
     *
     * Fetches one raw event: blocking reads wait until an event arrives or the server
     * closes the cursor, non-blocking reads issue at most one poll. Dedup lives in
     * _processEvent, at the recording point, so a duplicate is invisible ONLY there:
     * it still advances the resume token (below) and still runs the caller's cursor
     * lifecycle (a duplicate invalidate closes the cursor exactly like a recorded
     * one).
     *
     * Owns the cursor lifecycle for blocking reads: a closed cursor (an invalidate,
     * recorded or collapsed upstream) is self-healed by dropping it and reopening
     * from the resume token, which is already past the invalidation. Also retries
     * FCV-related transient errors (only when bgMutator is enabled); non-retryable
     * errors are thrown immediately. This is the single place where transient error
     * retry lives.
     *
     * @param {Object} st - Reader state (see _execute).
     * @param {boolean} [options.blocking] - Block until an event arrives (continuous
     *     and fetch-one-and-resume modes) instead of returning null on an empty batch.
     * @returns {Object|null} The raw change event, or null when no event was available
     *     (non-blocking reads only; a blocking read must never return null).
     * @private
     */
    static _nextEvent(st, {blocking = false} = {}) {
        while (true) {
            try {
                // A live cursor must exist by the time we read, regardless of mode.
                if (!st.cst || !st.cursor) {
                    ({cst: st.cst, cursor: st.cursor} = ChangeStreamReader._openChangeStream(
                        st.conn,
                        st.cfg,
                        st.resumeToken,
                        st.useStartAfter,
                    ));
                }

                // Pass the configured batch size through to the getMores: the
                // batch_size_1 variants read one event per getMore, the default
                // variants omit it and use the server default. Either way the
                // cursor helper consumes multi-event batches one event per step.
                const event = st.cst.getNextChange(st.cursor, {
                    blocking,
                    batchSize: st.cfg.batchSize ?? null,
                });
                if (event !== null) {
                    jsTest.log.debug("Next change event", {event});
                    st.resumeToken = event._id;
                    return event;
                }
                if (!blocking) {
                    return null;
                }

                ChangeStreamReader._closeCursor(st);
            } catch (e) {
                if (
                    !TestData.enableBgMutator ||
                    !ChangeStreamReader.kFCVRetryableErrors.includes(e.code)
                ) {
                    throw e;
                }

                jsTest.log.debug("ChangeStreamReader FCV error, will retry", {
                    instanceName: st.cfg.instanceName,
                    code: e.code,
                    error: e.message,
                });

                ChangeStreamReader._closeCursor(st);
            }
        }
    }

    /**
     * Read events continuously, keeping the cursor open.
     * Handles invalidate events by reopening the cursor with startAfter.
     * @param {Object} st - Reader state (see _execute).
     * @private
     */
    static _readContinuous(st) {
        const cfg = st.cfg;
        jsTest.log.info("ChangeStreamReader Starting continuous read", cfg);
        const events = [];

        // Read until numberOfEventsToRead events have been RECORDED. Duplicate command
        // (DDL) events keep advancing the resume token but are neither recorded nor counted.
        let count = 0;
        while (count < cfg.numberOfEventsToRead) {
            const event = ChangeStreamReader._nextEvent(st, {blocking: true});
            const didRecord = ChangeStreamReader._processEvent(st, event, count);
            if (didRecord) {
                count++;
            }
            events.push(event);

            if (isInvalidated(event)) {
                st.useStartAfter = true;
                ChangeStreamReader._closeCursor(st);
            }
        }

        jsTest.log.debug("ChangeStreamReader Read events", {
            config: cfg,
            readEvents: events,
        });
        ChangeStreamReader._closeCursor(st);
    }

    /**
     * Read all available events until the stream goes idle. Writers must be
     * finished before calling this method.
     *
     * A single empty poll does not end the drain: on a sharded stream the router
     * merges shard cursors and can return an empty batch while committed events
     * are still being merged. The drain ends only after kMaxConsecutiveEmptyPolls
     * empty polls in a row, or immediately when the cursor closes (an invalidated
     * stream delivers its final events with cursor id 0).
     *
     * @param {Object} st - Reader state (see _execute).
     * @param {boolean} reopenPerEvent - If true, reopen the cursor after every
     *   event (FOAR semantics). If false, keep it open and only reopen after
     *   invalidates (continuous semantics).
     * @private
     */
    static _drainEvents(st, reopenPerEvent) {
        const cfg = st.cfg;
        jsTest.log.info(
            `ChangeStreamReader Starting drain (reopenPerEvent=${reopenPerEvent})`,
            cfg,
        );

        const events = [];
        let count = 0;
        let emptyPolls = 0;

        // _nextEvent opens (and reopens) the cursor from st.resumeToken/st.useStartAfter.
        ChangeStreamReader._closeCursor(st);

        while (true) {
            const event = ChangeStreamReader._nextEvent(st);

            if (event) {
                emptyPolls = 0;

                const didRecord = ChangeStreamReader._processEvent(st, event, count);
                if (didRecord) {
                    count++;
                }
                events.push(event);

                const isInvalidate = isInvalidated(event);
                if (reopenPerEvent || isInvalidate) {
                    // Close the abandoned cursor server-side, then drop it: the next poll
                    // reopens from the resume token.
                    st.useStartAfter = isInvalidate;
                    ChangeStreamReader._closeCursor(st);
                }
            } else {
                if (st.cursor && st.cursor.id == 0) {
                    // A closed cursor is terminal regardless of idleness.
                    break;
                }
                if (++emptyPolls >= kMaxConsecutiveEmptyPolls) {
                    jsTest.log.info("ChangeStreamReader drain: stream idle, stopping", {
                        instanceName: cfg.instanceName,
                        recorded: count,
                        consecutiveEmptyPolls: emptyPolls,
                    });
                    break;
                }
                continue;
            }
        }

        ChangeStreamReader._closeCursor(st);
        jsTest.log.debug("ChangeStreamReader Read events", {
            config: cfg,
            readEvents: events,
        });
    }

    /**
     * Read events one at a time, re-creating the cursor when the resume point moves.
     * Uses resumeAfter with the previous event's token.
     * After an invalidate, uses startAfter to reopen the cursor.
     *
     * Plain FOAR reads with {blocking: true}: it needs an event to resume from, so
     * every iteration consumes one. With 'resumeFromPbrt' the read is non-blocking:
     * an iteration may come up empty. A count-based reader keeps its resume point at
     * the last delivered event token instead of adopting the empty batch's
     * postBatchResumeToken, which could be a high-water mark past events it still
     * owes. Drain readers have no expected count and still adopt the PBRT.
     *
     * @param {Object} st - Reader state (see _execute).
     * @param {boolean} resumeFromPbrt - Use non-blocking polls for a count-based reader,
     *   keeping the resume point at the last event token across empty batches.
     * @private
     */
    static _readFetchOneAndResume(st, resumeFromPbrt = false) {
        const cfg = st.cfg;
        jsTest.log.info(
            `ChangeStreamReader Starting fetch-one-and-resume (resumeFromPbrt=${resumeFromPbrt})`,
            cfg,
        );
        // Nothing to read: the prediction says the scope this reader watches produced no event.
        if (cfg.numberOfEventsToRead === 0) {
            return;
        }

        const events = [];

        let count = 0;
        // Consecutive PBRT iterations that recorded no event. Only a drain reader
        // (no expected count) can conclude from an empty poll that no more events
        // are coming: a walk that legitimately delivered fewer recordable events
        // than predicted (duplicates collapsed, or a removed shard held some) must
        // stop here instead of spinning until the verifier timeout and hanging
        // joinAll(). A count-based reader runs concurrently with the writers, where
        // an empty poll is expected between events, so it keeps polling.
        const isDrain = cfg.numberOfEventsToRead == null;
        let emptyPolls = 0;
        assert.soon(
            () => {
                // The point the live cursor is positioned at, before this poll.
                const resumePoint = st.resumeToken;
                const event = ChangeStreamReader._nextEvent(st, {blocking: !resumeFromPbrt});
                if (event) {
                    const didRecord = ChangeStreamReader._processEvent(st, event, count);
                    if (didRecord) {
                        count++;
                    }
                    emptyPolls = 0;
                    events.push(event);
                    st.useStartAfter = isInvalidated(event);
                } else {
                    // Empty batch (PBRT mode only). A count-based reader keeps resuming
                    // from the last event token: adopting a high-water mark could move
                    // it past events it still owes. Drain readers still adopt the PBRT
                    // to decide when the stream is idle.
                    if (isDrain || !resumeFromPbrt) {
                        st.resumeToken = st.cst.getResumeToken(st.cursor);
                    }
                    if (isDrain && ++emptyPolls >= kMaxConsecutiveEmptyPolls) {
                        jsTest.log.info(
                            "ChangeStreamReader PBRT drain: stream idle, stopping early",
                            {
                                instanceName: cfg.instanceName,
                                recorded: count,
                                expected: cfg.numberOfEventsToRead,
                            },
                        );
                        ChangeStreamReader._closeCursor(st);
                        return true;
                    }
                }

                // Re-create the cursor only when the resume point moved, or when the
                // server closed it. A closed cursor is only replaced on an empty poll:
                // the pending batch is empty then, so no event is dropped with it.
                const cursorGone = !event && st.cursor && st.cursor.id == 0;
                if (cursorGone || !resumeTokensEqual(st.resumeToken, resumePoint)) {
                    ChangeStreamReader._closeCursor(st);
                }
                return count >= cfg.numberOfEventsToRead;
            },
            () =>
                `${cfg.instanceName}: recorded ${count} of ${cfg.numberOfEventsToRead} events; stream idle`,
            15 * 60 * 1000, // 15 minutes.
        );

        jsTest.log.info("ChangeStreamReader Read events", {
            config: cfg,
            readEvents: events,
        });
    }
}

export {ChangeStreamReader, ChangeStreamReadingMode};
