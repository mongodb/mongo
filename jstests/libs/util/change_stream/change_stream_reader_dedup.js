/**
 * Deduplication for the FSM change-stream reader.
 *
 * Two distinct server behaviours surface the same logical DDL operation as more than one
 * event, identical except clusterTime/_id/wallTime:
 *
 * - A retried sharding notification (shardsvrNotifyShardingEvent) can surface the same
 *   command change event twice.
 * - A broadcast DDL (e.g. the drop half of a cross-DB rename, or a movePrimary's untracked
 *   collection move) writes the operation on every participating shard. A collection-scoped
 *   stream closes at the first copy (invalidate), but a database/cluster stream merges the
 *   shards and emits one event per shard.
 *
 * This tracker lets the reader collapse such duplicates at read time so it reads exactly
 * one event per logical operation, and downstream counting/matching sees a clean sequence.
 * Pure JS (no server dependency).
 */

/**
 * Builds a stable, per-operation dedup key for command/DDL change events, or null when the
 * event must never be deduplicated. Keys use an identifier that is minted once per
 * collection/operation incarnation, so it is identical across the duplicate copies of one
 * operation yet distinct across legitimate re-occurrences:
 *
 * - reshardCollection (also emitted by moveCollection/unshardCollection): keyed by
 *   `ns | operationDescription.reshardUUID` — the reshard operation's own UUID.
 * - shardCollection: keyed by `ns | uuid` — the collection UUID, present in the event when
 *   showExpandedEvents is on. shard -> unshard -> shard never collapses: unsharding commits a
 *   brand-new collection, so each shardCollection incarnation carries a fresh UUID.
 * - drop: keyed by `ns | collectionUUID` — the dropped collection incarnation. Every shard
 *   that drops that incarnation reports the same UUID (per-shard duplicates collapse), while
 *   drop -> recreate -> drop carries a fresh UUID (never collapses).
 *
 * @param {Object} event - A change stream event.
 * @returns {string|null}
 */
function makeCommandDedupKey(event) {
    if (!event || !event.ns || !event.ns.db || !event.ns.coll) {
        return null;
    }
    const ns = `${event.ns.db}.${event.ns.coll}`;
    switch (event.operationType) {
        case "reshardCollection":
            if (
                !event.hasOwnProperty("operationDescription") ||
                event.operationDescription.reshardUUID === undefined
            ) {
                return null;
            }
            return `${ns}|reshard|${tojson(event.operationDescription.reshardUUID)}`;
        case "shardCollection":
            if (event.uuid === undefined) {
                return null;
            }
            return `${ns}|shard|${tojson(event.uuid)}`;
        case "drop":
            if (event.collectionUUID === undefined) {
                return null;
            }
            return `${ns}|drop|${tojson(event.collectionUUID)}`;
        default:
            return null;
    }
}

/**
 * Tracks which command (DDL) events a reader has already emitted, so a subsequently observed
 * duplicate copy is collapsed (not recorded/counted).
 */
class DedupCommandEventTracker {
    /**
     * @param {Array<string>} [seedKeys] - Dedup keys already emitted before the reader's
     *     start point, so it collapses a duplicate whose first copy precedes the start.
     */
    constructor(seedKeys = []) {
        this._seenKeys = new Set(seedKeys);
        this._duplicateCount = 0;
        // Set when a duplicate DDL copy is collapsed: at collection scope the copy's own
        // invalidate event follows it immediately and must collapse with its drop.
        this._collapseNextInvalidate = false;
    }

    /**
     * Returns true when `event` is a duplicate event that should be collapsed.
     * @param {Object} event - A change stream event.
     * @returns {boolean}
     */
    shouldSkip(event) {
        if (event && event.operationType === "invalidate") {
            const duplicate = this._collapseNextInvalidate;
            this._collapseNextInvalidate = false;
            if (duplicate) {
                this._duplicateCount++;
            }
            return duplicate;
        }
        const key = makeCommandDedupKey(event);
        if (key !== null) {
            if (this._seenKeys.has(key)) {
                // Collapsed duplicate copy (e.g. the same drop reported by a second
                // shard): the invalidate the copy induces must collapse with it.
                this._collapseNextInvalidate = true;
                this._duplicateCount++;
                return true;
            }
            this._seenKeys.add(key);
        }
        // Any emitted event breaks adjacency: a later invalidate belongs to a different
        // logical operation (the copy's own invalidate may have been swallowed by the
        // server, or this stream does not invalidate on drop at all).
        this._collapseNextInvalidate = false;
        return false;
    }

    /**
     * Number of duplicate command events collapsed so far.
     * @returns {number}
     */
    getDuplicateCount() {
        return this._duplicateCount;
    }
}

export {makeCommandDedupKey, DedupCommandEventTracker};
