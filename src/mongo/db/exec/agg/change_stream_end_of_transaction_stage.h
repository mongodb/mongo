// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/exec_pipeline.h"
#include "mongo/db/exec/agg/queue_stage.h"
#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/functional/hash.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
class ClockSource;
class Pipeline;
}  // namespace mongo

namespace mongo::exec::agg {

/**
 * Identifies a transaction observed by the end-of-transaction synthesis stage: the logical session
 * id and transaction number carried by the shards' accounting control events.
 */
using EndOfTransactionTxnId = std::pair<LogicalSessionId, TxnNumber>;

/**
 * Hasher for 'EndOfTransactionTxnId'. 'LogicalSessionId' does not support 'absl::Hash', so the
 * default hasher cannot be used.
 */
struct EndOfTransactionTxnIdHash {
    std::size_t operator()(const EndOfTransactionTxnId& txnId) const {
        std::size_t hash = LogicalSessionIdHash{}(txnId.first);
        boost::hash_combine(hash, txnId.second);
        return hash;
    }
};

/**
 * The commit-time accounting metadata ('endOfTransactionScopes') carried by a shard's
 * end-of-transaction control event. It identifies the shard that produced the record and that
 * shard's view of the transaction's write participants, which the router uses to decide when the
 * transaction is complete for the watched scope.
 */
struct EndOfTransactionScopes {
    static EndOfTransactionScopes createFromDocument(const Document& scopes);

    bool operator==(const EndOfTransactionScopes& other) const = default;

    // The shard that produced the accounting record.
    ShardId shardId;
    // Map from collection namespace to the shards that wrote it.
    std::map<std::string, std::set<ShardId>> collectionParticipants;
    // Map from database name to the shards that wrote at least one namespace in it.
    std::map<std::string, std::set<ShardId>> databaseParticipants;
    // All shards that wrote transaction data.
    std::set<ShardId> clusterParticipants;
};

/**
 * A shard's end-of-transaction (EOT) accounting control event.
 *
 * Each write participant produces one such event; the router-side synthesis stage accumulates them
 * and turns them into the user-visible 'endOfTransaction' event once the transaction is complete
 * for the watched scope. This mirrors how topology control events are parsed into dedicated
 * structs, so the event's fields are validated and typed in one place instead of being read
 * ad-hoc from the raw control document.
 */
struct EndOfTransactionControlEvent {
    // Parses an accounting control event. The document must carry the accounting metadata
    // ('endOfTransactionScopes').
    static EndOfTransactionControlEvent createFromDocument(const Document& event);

    // Serializes the event into the user-visible 'endOfTransaction' change event document, using
    // 'resumeToken' as both the resume token ('_id') and the sort key. The internal accounting
    // metadata is not part of the user-visible event and is omitted. The 'operationDescription'
    // field is emitted only when 'showExpandedEvents' is true and the 'commitTimestamp' field only
    // when 'showCommitTimestamp' is true, mirroring regular change events.
    Document toDocument(const Value& resumeToken,
                        bool showExpandedEvents,
                        bool showCommitTimestamp) const;

    bool operator==(const EndOfTransactionControlEvent& other) const;

    Timestamp clusterTime;
    Date_t wallTime;
    LogicalSessionId lsid;
    TxnNumber txnNumber;
    // The transaction's commit timestamp; present only for cross-shard transactions.
    boost::optional<Timestamp> commitTimestamp;
    // The accounting metadata identifying the writing shard and its participant view.
    EndOfTransactionScopes scopes;
};

/**
 * The state of a transaction that 'evictOlderThan()' has just removed from the aggregator because
 * it was overdue while still incomplete for the watched scope. It is a detached snapshot handed to
 * the caller; transactions that are still being tracked live in the aggregator's private
 * 'PendingTransaction' entries.
 */
struct EvictedTransaction {
    EndOfTransactionTxnId txnId;
    // The largest commit-entry timestamp observed for the transaction; its age.
    Timestamp maxTs;
    // Expected participant shards for the watched scope whose record was never observed.
    std::set<ShardId> missingShards;
};

/**
 * A transaction that has completed for the watched scope: the accounting record with the largest
 * commit-entry timestamp, together with the sort key (resume token) that the record arrived with.
 * The sort key is carried alongside because the record that completes the transaction is not
 * necessarily the last one observed, so its sort key cannot be recovered from the triggering
 * record.
 */
struct CompletedEndOfTransaction {
    EndOfTransactionControlEvent record;
    Value sortKey;
    // Expected participants whose record was never observed because the shard is no longer a
    // cluster member (ignoreRemovedShards mode). Empty when every participant was observed.
    std::set<ShardId> removedShards;
};

/**
 * A function that returns whether a shard is still a member of the cluster. Used in
 * ignoreRemovedShards mode, where a participant that was removed can never deliver its accounting
 * record and must not hold the transaction back.
 */
using EndOfTransactionIsShardAvailableFn = std::function<bool(const ShardId&)>;

/**
 * Accumulates the per-shard accounting control events observed by a single change stream, keyed by
 * (lsid, txnNumber), and decides when a transaction is complete for the stream's watched scope.
 *
 * Completion is purely set-based, driven by the participant shard sets carried on the accounting
 * control events. Overdue entries can be evicted by age ('evictOlderThan()'). Shard availability
 * and the on-demand lookback are not implemented yet.
 */
class EndOfTransactionAggregator {
public:
    explicit EndOfTransactionAggregator(const boost::intrusive_ptr<ExpressionContext>& expCtx);

    // Drains the process-global tracked gauge for any entries still pending at destruction:
    // entries removed without a set-based completion would otherwise leave the gauge inflated
    // for the lifetime of the process.
    ~EndOfTransactionAggregator();

    /**
     * Records an accounting control event, arriving with 'sortKey'. Returns the completing
     * transaction, which the caller serializes into the user-visible 'endOfTransaction' event
     * document, or boost::none if the transaction is not yet complete for the watched scope.
     */
    boost::optional<CompletedEndOfTransaction> tryCompleteTransaction(
        const EndOfTransactionControlEvent& controlEvent, const Value& sortKey);

    /**
     * Sets the function that the completion predicate calls to tell whether a participant is still
     * a cluster member: a transaction is complete once every expected participant was observed or
     * is unavailable (removed from the cluster). Must be set before any record is tracked. It is
     * called only while a record of the transaction is processed: a pending transaction is not
     * re-evaluated when availability changes later. Without it, every shard is available.
     */
    void setIsShardAvailableFn(EndOfTransactionIsShardAvailableFn isShardAvailableFn) {
        _isShardAvailableFn = std::move(isShardAvailableFn);
    }

    /**
     * Returns whether the record's 'scopes' come from a write participant of the watched scope.
     */
    bool isFromWatchedScopeParticipant(const EndOfTransactionScopes& scopes) const;

    /**
     * The number of transactions currently tracked by this aggregator.
     */
    size_t size() const {
        return _entries.size();
    }

    /**
     * Removes and returns, oldest first, every tracked transaction that is overdue: its largest
     * observed timestamp 'maxTs' satisfies 'maxTs.secs + delay < mergePosition.secs' (the delay is
     * oplog time, compared strictly on whole seconds so that more than 'delay' seconds have
     * really passed). 'mergePosition' is the results merger's merge
     * frontier: every record at or below it has already been delivered from every shard, so a
     * record still missing is considered lost. The caller decides what an eviction means (failing
     * the stream or silently dropping the event). Runs in O(evicted + log n).
     */
    std::vector<EvictedTransaction> evictOlderThan(Timestamp mergePosition, Seconds delay);

    /**
     * Sets the earliest timestamp an entry's age can have: an entry whose largest observed
     * timestamp is earlier is aged from 'floor' instead. A stream rebuilt for a lookback uses its
     * resume point, because the merge position is seeded there while the records before it are
     * still being delivered. Must be set before any record is tracked.
     */
    void setAgeFloor(Timestamp floor) {
        invariant(_entries.empty());
        _ageFloor = floor;
    }

    size_t ageIndexSize_forTest() const {
        return _byMaxTs.size();
    }

    /**
     * Removes any state tracked for the transaction, used when its required lookback is refused.
     */
    void dropTransaction(const LogicalSessionId& lsid, TxnNumber txnNumber);

private:
    struct PendingTransaction {
        // Expected participant shards for the watched scope, from the record's metadata.
        std::set<ShardId> expected;
        // Shard ids whose accounting record has been observed for this transaction.
        std::set<ShardId> seen;
        // The accounting control event with the largest commit-entry timestamp observed so far.
        EndOfTransactionControlEvent completingRecord;
        // This entry's node in '_byMaxTs', keyed by 'completingRecord.clusterTime'. Multimap
        // iterators stay valid across unrelated inserts and erases; it is replaced on re-keying.
        std::multimap<Timestamp, EndOfTransactionTxnId>::iterator ageIndexPosition;
        // The sort key (resume token) that 'completingRecord' arrived with.
        Value completingSortKey;
        // Estimated bytes held by this entry; kept in sync with the tracked-bytes metric so every
        // erase subtracts exactly what the insert (and any later mutation) added.
        size_t approxSizeBytes = 0;
    };

    using EntryMap =
        stdx::unordered_map<EndOfTransactionTxnId, PendingTransaction, EndOfTransactionTxnIdHash>;

    // Returns whether every expected participant of 'entry' was observed or is unavailable,
    // collecting the unavailable ones that were not observed in 'removed'.
    bool _isComplete(const PendingTransaction& entry, std::set<ShardId>& removed) const;

    // Removes an entry from both containers and updates the tracked gauge. Every removal path
    // must go through here so that '_entries' and '_byMaxTs' never diverge.
    void _eraseEntry(EntryMap::iterator it);

    // Returns the estimated number of bytes held by 'entry'.
    static size_t _estimateEntrySizeInBytes(const PendingTransaction& entry);

    // Applies the difference between 'newSizeBytes' and the entry's stored estimate to the
    // process-global tracked-bytes metric, then records 'newSizeBytes' on the entry.
    static void _updateEntrySizeMetric(PendingTransaction& entry, size_t newSizeBytes);

    // Returns the participant shards that the watched scope expects, from the accounting metadata.
    std::set<ShardId> _expectedShardsForWatchedScope(const EndOfTransactionScopes& scopes) const;

    // The watched change stream, used to resolve the stream's type and namespace.
    ChangeStream _changeStream;
    EntryMap _entries;
    // Age index over '_entries', ordered by each transaction's largest observed timestamp so the
    // oldest entries can be found without scanning. A multimap: two transactions can share a
    // timestamp. Invariant: '_byMaxTs.size() == _entries.size()'.
    std::multimap<Timestamp, EndOfTransactionTxnId> _byMaxTs;

    // See 'setIsShardAvailableFn()'. Strict mode keeps the default: every shard is available.
    EndOfTransactionIsShardAvailableFn _isShardAvailableFn = [](const ShardId&) {
        return true;
    };

    // See 'setAgeFloor()'.
    Timestamp _ageFloor;
};

/**
 * Callback invoked with a synthesized event that survived the user stages, so the caller can
 * advance the results merger's client-visible post-batch resume token to the event's token.
 *
 * In production the callback forwards the event to the preceding topology-change stage, which owns
 * the results merger. Tests may replace it to observe the events that would be forwarded.
 */
using EndOfTransactionPbrtAdvancer = std::function<void(const Document&)>;

/**
 * Returns the results merger's merge position: the cluster time up to which every merged shard has
 * delivered all of its records. In production it reads the preceding topology-change stage; tests
 * may replace it to drive eviction deterministically.
 */
using EndOfTransactionMergePositionProvider = std::function<Timestamp()>;

/**
 * Test-only: resets the process-wide eviction-log severity suppressors to use 'cs' as their clock
 * source, so tests can drive suppression and expiry deterministically. Pass nullptr to restore the
 * system clock. Not thread-safe.
 */
void resetEvictionLogSeveritySuppressors_forTest(ClockSource* cs);

/**
 * An internal router-side stage used as part of the V2 change streams infrastructure to synthesize
 * user-visible 'endOfTransaction' events from the accounting control events produced by the shards.
 *
 * It is placed immediately after 'ChangeStreamHandleTopologyChangeV2' in the router part of a V2
 * change stream pipeline. Non-control events pass through unmodified. Topology control events must
 * have been consumed by the topology stage, so receiving one here is a programming error.
 * Accounting control events are accumulated per transaction and turned into a user-visible event
 * once the transaction completes for the watched scope.
 */
class ChangeStreamEndOfTransactionStage final : public Stage {
public:
    ChangeStreamEndOfTransactionStage(std::string_view stageName,
                                      const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                                      std::shared_ptr<mongo::Pipeline> userPipeline);

    /**
     * Replaces the callback invoked with a synthesized event that survived the user stages, so
     * tests can observe the events that would be forwarded to the topology-change stage.
     */
    void setPbrtAdvancer_forTest(EndOfTransactionPbrtAdvancer advancer);

    /**
     * Replaces the shard availability that 'ignoreRemovedShards' streams use to decide which
     * participants were removed.
     */
    void setIsShardAvailableFn_forTest(EndOfTransactionIsShardAvailableFn isShardAvailableFn);

    /**
     * Replaces the provider of the merge position that the eviction sweep compares against.
     */
    void setMergePositionProvider_forTest(EndOfTransactionMergePositionProvider provider);

    /**
     * The number of transactions currently tracked by the aggregator.
     */
    size_t numTrackedTransactions_forTest() const {
        return _aggregator.size();
    }

private:
    GetNextResult doGetNext() final;

    void doDispose() final;

    void detachFromOperationContext() final;

    void reattachToOperationContext(OperationContext* opCtx) final;

    /**
     * Handles an accounting control event. Returns the synthesized user-visible event when the
     * transaction completes and the event survives the user stages, otherwise boost::none.
     */
    boost::optional<Document> _handleAccountingControlEvent(const Document& controlEvent);

    /**
     * Returns whether 'sortKey' (the completing record's token) sorts strictly before the stream's
     * resume point, meaning it was already delivered; a token equal to it is still emitted for
     * EnsureResumeTokenPresent.
     */
    bool _isBeforeResumePoint(const Value& sortKey) const;

    /**
     * Returns whether 'sortKey' is at the client's resume point, identifying the accounting record
     * whose synthesized event the client already consumed. The match is by stream position and
     * event identity, including the fragment number, so it works even when the control event and
     * the client's token use different token versions. Directly constructed unit tests may omit the
     * resume spec, in which case this returns false.
     */
    bool _isAtResumePoint(const Value& sortKey) const;

    /**
     * The outcome of handling a record that may require an end-of-transaction lookback.
     */
    enum class LookbackOutcome {
        // The record is handled normally: the caller continues processing it.
        kProceed,
        // A live record's required lookback was refused because it exceeded
        // 'changeStreamEndOfTransactionMaxLookbackSeconds'; the caller must not track or emit the
        // transaction.
        kAbandoned,
        // The record is below the resume point, so it is not the completing record of a live event,
        // and its commit floor precedes the scan start, so an earlier record of the transaction was
        // not scanned and the current scan cannot reconstruct it. The caller must not track it; a
        // live transaction is reconstructed by the rebuild its at-or-after-resume record triggers.
        kSkipUnreconstructible,
    };

    /**
     * Handles an accounting record that may require an end-of-transaction lookback because its
     * commit floor precedes the stream's scanned-from point. 'raisePosition' is the record's resume
     * token, where a kickback is raised.
     *
     * A record at or after the resume point is live: within
     * 'changeStreamEndOfTransactionMaxLookbackSeconds' it raises a
     * 'ChangeStreamEndOfTransactionBackfillRequired' exception and does not return; beyond it the
     * transaction is abandoned (fatal for a 'required' stream, omitted for 'whenAvailable') and
     * kAbandoned is returned so the caller does not track or emit it.
     *
     * A record below the resume point cannot be the completing record of a live event and never
     * drives a lookback, but its transaction can still be live because its commit span can straddle
     * the resume point. Every record of a transaction carries the same commit floor, so a floor at
     * or after the scan start means the transaction's records were all scanned (kProceed); a floor
     * before the scan start means an earlier record was not scanned and it cannot complete here
     * (kSkipUnreconstructible).
     */
    LookbackOutcome _handleRequiredLookback(const EndOfTransactionControlEvent& controlEvent,
                                            const Value& raisePosition);

    /**
     * Raises the internal 'ChangeStreamEndOfTransactionBackfillRequired' kickback that the router
     * catches outside the pipeline to rebuild the stream from 'floor'. Does not return.
     */
    MONGO_COMPILER_NORETURN void _raiseBackfillRequired(Timestamp floor,
                                                        const Value& raisePosition);

    /**
     * Builds the executable form of '_userPipeline' into '_subExecPipeline'. A no-op when the
     * change stream has no user stages.
     */
    void _buildSubPipeline();

    /**
     * Runs the synthesized event through the user sub-pipeline, returning the transformed event, or
     * boost::none if the sub-pipeline filtered it out.
     */
    boost::optional<Document> _applyUserPipeline(const Document& event);

    /**
     * Forwards a synthesized event that survived the user stages to the preceding
     * 'ChangeStreamHandleTopologyChangeV2' stage, so that the results merger advances its
     * client-visible post-batch resume token to the event's token. This is the production
     * implementation of '_pbrtAdvancer'.
     */
    void _forwardPbrtToTopologyStage(const Document& event);

    /**
     * Reads the eviction progress (see
     * 'ChangeStreamHandleTopologyChangeV2Stage::getEvictionProgress()') from the preceding
     * 'ChangeStreamHandleTopologyChangeV2' stage. This is the production implementation of
     * '_mergePositionProvider'.
     */
    Timestamp _readMergePositionFromTopologyStage();

    /**
     * Evicts every tracked transaction whose largest timestamp is at least the configured delay
     * behind the merge position. A 'required' stream fails; a 'whenAvailable' stream drops the
     * entry (its event is never emitted), logs, and counts the eviction. A no-op, without reading
     * the merge position, when nothing is tracked, and when no progress is known yet.
     */
    void _evictStaleTransactions();

    EndOfTransactionAggregator _aggregator;

    // A copy of the user-defined single-document transformation stages that run on the shards, in
    // pipeline order. Null when the change stream has no such stages.
    std::shared_ptr<mongo::Pipeline> _userPipeline;

    // The executable form of '_userPipeline', built in the constructor. Null when the change stream
    // has no user stages.
    std::unique_ptr<exec::agg::Pipeline> _subExecPipeline;

    // The source stage of '_subExecPipeline', used to feed each synthesized event into it.
    exec::agg::QueueStage* _subExecQueue = nullptr;

    EndOfTransactionPbrtAdvancer _pbrtAdvancer;

    EndOfTransactionMergePositionProvider _mergePositionProvider;

    // Whether the change stream was opened with 'showExpandedEvents'. Controls whether the
    // synthesized event carries an 'operationDescription' field.
    const bool _showExpandedEvents;

    // Whether the change stream was opened with 'showCommitTimestamp'. Controls whether the
    // synthesized event carries a 'commitTimestamp' field.
    const bool _showCommitTimestamp;

    // Whether the stream was opened with 'showEndOfTransaction: "required"'. Decides what evicting
    // an incomplete transaction means: failing the stream versus omitting the event.
    const bool _endOfTransactionRequired;

    // Whether the stream was opened with 'ignoreRemovedShards: true'. Only then do removed
    // participants complete a transaction best-effort instead of failing the stream.
    const bool _ignoreRemovedShards;

    // The stream's resume point T0; only a commit entry at or after it is live.
    Timestamp _resumePoint;

    // The stream's resolved resume token; a completing record whose token sorts before it was
    // already delivered. Absent when the stream has no resume option (unit tests).
    boost::optional<ResumeTokenData> _resumeToken;

    // The lowest timestamp the stream has scanned from: the backfilling start point when rebuilt
    // for a lookback, otherwise T0. A live record whose commit floor precedes it needs a lookback.
    Timestamp _scannedFrom;
};

}  // namespace mongo::exec::agg
