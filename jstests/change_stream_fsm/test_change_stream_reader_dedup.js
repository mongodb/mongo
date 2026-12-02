/**
 * Unit tests for the FSM reader's DDL duplicate collapsing
 * (DedupCommandEventTracker / makeCommandDedupKey). No server required.
 *
 * The tracker exists because the server can surface one logical DDL operation as several
 * events that differ only in clusterTime/_id/wallTime: a retried sharding notification, or a
 * broadcast DDL written on every participating shard (e.g. the drop half of a cross-DB
 * rename, which a database-scoped stream merges into one event per shard).
 *
 * @tags: [
 *   uses_change_streams,
 * ]
 */
import {describe, it} from "jstests/libs/mochalite.js";
import {
    DedupCommandEventTracker,
    makeCommandDedupKey,
} from "jstests/libs/util/change_stream/change_stream_reader_dedup.js";

const NS = {db: "test_cs", coll: "test_coll_fsm"};

function dropEvent(collectionUUID) {
    return {operationType: "drop", ns: NS, collectionUUID};
}

function shardCollectionEvent(uuid) {
    return {operationType: "shardCollection", ns: NS, uuid};
}

function reshardEvent(reshardUUID) {
    return {
        operationType: "reshardCollection",
        ns: NS,
        operationDescription: {reshardUUID},
    };
}

describe("makeCommandDedupKey", function () {
    it("keys a drop by its collection incarnation", () => {
        const uuid = new ObjectId().str;
        assert.eq(makeCommandDedupKey(dropEvent(uuid)), makeCommandDedupKey(dropEvent(uuid)));
        assert.neq(
            makeCommandDedupKey(dropEvent(uuid)),
            makeCommandDedupKey(dropEvent(new ObjectId().str)),
        );
    });

    it("never dedups a drop without a collectionUUID", () => {
        assert.eq(makeCommandDedupKey(dropEvent(undefined)), null);
    });

    it("keys the existing sharding command events", () => {
        assert.neq(makeCommandDedupKey(shardCollectionEvent(new ObjectId().str)), null);
        assert.neq(makeCommandDedupKey(reshardEvent(new ObjectId().str)), null);
    });

    it("does not dedup nameless or unknown operations", () => {
        assert.eq(makeCommandDedupKey(null), null);
        assert.eq(makeCommandDedupKey({operationType: "insert", ns: NS}), null);
        assert.eq(makeCommandDedupKey({operationType: "drop", ns: null}), null);
    });
});

describe("DedupCommandEventTracker", function () {
    it("collapses a per-shard duplicate drop, keeps a later incarnation", () => {
        const tracker = new DedupCommandEventTracker();
        const first = new ObjectId().str;
        const second = new ObjectId().str;

        assert.eq(tracker.shouldSkip(dropEvent(first)), false, "first copy must be emitted");
        assert.eq(tracker.shouldSkip(dropEvent(first)), true, "per-shard copy must collapse");
        assert.eq(tracker.shouldSkip(dropEvent(second)), false, "new incarnation must be emitted");
        assert.eq(tracker.getDuplicateCount(), 1);
    });

    it("collapses a duplicate whose first copy precedes the start point (seedKeys)", () => {
        const uuid = new ObjectId().str;
        const seedKeys = [makeCommandDedupKey(dropEvent(uuid))];
        const tracker = new DedupCommandEventTracker(seedKeys);
        assert.eq(tracker.shouldSkip(dropEvent(uuid)), true);
    });

    it("collapses only the invalidate a collapsed drop induced", () => {
        const tracker = new DedupCommandEventTracker();
        const invalidate = {operationType: "invalidate"};
        const insert = {operationType: "insert", ns: NS, documentKey: {_id: 1}};

        assert.eq(tracker.shouldSkip(invalidate), false, "first invalidate must be emitted");
        assert.eq(
            tracker.shouldSkip(invalidate),
            false,
            "an invalidate with no collapsed drop before it is not a duplicate",
        );
        assert.eq(tracker.shouldSkip(insert), false);
        assert.eq(tracker.getDuplicateCount(), 0);
    });

    it("collapses the second invalidate of a per-shard drop pair", () => {
        const tracker = new DedupCommandEventTracker();
        const uuid = new ObjectId().str;
        const drop = dropEvent(uuid);
        const invalidate = {operationType: "invalidate"};

        // Each shard reports the drop and the invalidation it caused.
        assert.eq(tracker.shouldSkip(drop), false, "first drop is emitted");
        assert.eq(tracker.shouldSkip(invalidate), false, "first invalidate is emitted");
        assert.eq(tracker.shouldSkip(dropEvent(uuid)), true, "per-shard drop collapses");
        assert.eq(tracker.shouldSkip(invalidate), true, "per-shard invalidate collapses");
        assert.eq(tracker.getDuplicateCount(), 2);
    });

    it("does not let a collapsed drop's flag eat a later legitimate invalidate", () => {
        const tracker = new DedupCommandEventTracker();
        const firstIncarnation = new ObjectId().str;
        const secondIncarnation = new ObjectId().str;
        const invalidate = {operationType: "invalidate"};

        assert.eq(tracker.shouldSkip(dropEvent(firstIncarnation)), false);
        assert.eq(tracker.shouldSkip(invalidate), false);
        // Second shard's copy: the server swallowed its invalidate (same-clusterTime case),
        // so no second invalidate arrives before the walk moves on.
        assert.eq(
            tracker.shouldSkip(dropEvent(firstIncarnation)),
            true,
            "per-shard drop collapses",
        );
        assert.eq(tracker.shouldSkip({operationType: "create", ns: NS}), false);
        // The collection is recreated and dropped again: a fresh incarnation is a new
        // logical drop, and its invalidate must be emitted (the create broke adjacency).
        assert.eq(tracker.shouldSkip(dropEvent(secondIncarnation)), false);
        assert.eq(tracker.shouldSkip(invalidate), false, "later invalidate must be emitted");
        assert.eq(tracker.getDuplicateCount(), 1);
    });

    it("leaves non-dedupable events alone", () => {
        const tracker = new DedupCommandEventTracker();
        const insert = {operationType: "insert", ns: NS, documentKey: {_id: 1}};
        assert.eq(tracker.shouldSkip(insert), false);
        assert.eq(tracker.shouldSkip(insert), false);
        assert.eq(tracker.getDuplicateCount(), 0);
    });
});
